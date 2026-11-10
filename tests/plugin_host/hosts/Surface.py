# Headless. Surface can be constructed without a slicing context.
# Layer, PrintObject and Print stay in the slice-step scripts.
import orca

ring = orca.host.Polygon()
ring.set_points([
    orca.host.Point(0, 0),
    orca.host.Point(1000000, 0),
    orca.host.Point(1000000, 1000000),
])
surface = orca.host.Surface(orca.host.SurfaceType.stTop, orca.host.ExPolygon(ring))
print("surface_type", surface.surface_type)
print("expolygon", surface.expolygon.num_contours())
print("area", surface.area())
print("is_top", surface.is_top())
print("is_bottom", surface.is_bottom())
print("is_bridge", surface.is_bridge())
print("is_internal", surface.is_internal())
print("is_external", surface.is_external())
print("is_solid", surface.is_solid())
