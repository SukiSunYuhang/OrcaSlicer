# Headless. Coordinates are millimetres. One call per bound member.
import orca

box = orca.host.BoundingBox((0, 0, 0), (2, 4, 6))
print("defined", box.defined)
print("min", box.min)
print("max", box.max)
print("size", box.size)
print("center", box.center)
print("radius", box.radius)
