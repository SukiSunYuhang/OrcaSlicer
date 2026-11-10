# Headless. Constructs its own Point. One call per bound member.
import orca

point = orca.host.Point(1, 2)
print("x", point.x)
print("y", point.y)
point.x = 3
point.y = 4
print("x", point.x)
print("y", point.y)
