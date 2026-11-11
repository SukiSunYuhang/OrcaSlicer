# Headless. BoundingBox has no constructor; it comes back from a mesh.
import orca

box = fixture_volume.bounding_box()
print("defined", box.defined)
print("min", len(box.min))
print("max", len(box.max))
print("size", len(box.size))
print("center", len(box.center))
print("radius", box.radius > 0)
