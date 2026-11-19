# 三角形 (0,0)、(1 mm, 0)、(1 mm, 1 mm)，面积是正方形的一半。
import numpy as np
import orca

ring = orca.host.Polygon()
ring.set_points(np.array([
    [0, 0],
    [1000000, 0],
    [1000000, 1000000],
], dtype=np.int64))
surface = orca.host.Surface(orca.host.SurfaceType.stTop, orca.host.ExPolygon(ring))
assert surface.surface_type == orca.host.SurfaceType.stTop
assert surface.expolygon.num_contours() == 1
assert surface.area() == 500000000000.0
assert surface.is_top() is True
assert surface.is_bottom() is False
assert surface.is_bridge() is False
assert surface.is_internal() is False
assert surface.is_external() is True
assert surface.is_solid() is True

bottom = orca.host.Surface(orca.host.SurfaceType.stBottom)
assert bottom.surface_type == orca.host.SurfaceType.stBottom
assert bottom.area() == 0
assert bottom.is_bottom() is True
assert bottom.is_top() is False
assert bottom.is_bridge() is False
assert bottom.is_external() is True
assert bottom.is_solid() is True

bottom_bridge = orca.host.Surface(orca.host.SurfaceType.stBottomBridge)
assert bottom_bridge.is_bottom() is True
assert bottom_bridge.is_bridge() is True
assert bottom_bridge.is_external() is True
assert bottom_bridge.is_solid() is True

internal = orca.host.Surface(orca.host.SurfaceType.stInternal)
assert internal.is_internal() is True
assert internal.is_external() is False
assert internal.is_solid() is False
assert internal.is_bridge() is False

internal_solid = orca.host.Surface(orca.host.SurfaceType.stInternalSolid)
assert internal_solid.is_internal() is True
assert internal_solid.is_solid() is True
assert internal_solid.is_bridge() is False

internal_bridge = orca.host.Surface(orca.host.SurfaceType.stInternalBridge)
assert internal_bridge.is_bridge() is True
assert internal_bridge.is_internal() is True
assert internal_bridge.is_external() is False
assert internal_bridge.is_solid() is True

surface.thickness = 3
surface.bridge_angle = 1.5
surface.extra_perimeters = 2
assert surface.thickness == 3
assert surface.bridge_angle == 1.5
assert surface.extra_perimeters == 2
print("ok")
