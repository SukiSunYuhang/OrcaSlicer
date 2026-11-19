import orca

point = orca.host.Point(1, 2)
assert (point.x, point.y) == (1, 2)
point.x = 3
point.y = 4
assert (point.x, point.y) == (3, 4)

added = orca.host.Point(1, 2) + orca.host.Point(3, 4)
assert (added.x, added.y) == (4, 6)
subtracted = orca.host.Point(5, 7) - orca.host.Point(1, 2)
assert (subtracted.x, subtracted.y) == (4, 5)
# Point(double, double) 用 std::round，半数远离 0。1.5 * 3 = 4.5，得到 5。
scaled = orca.host.Point(2, 3) * 2
assert (scaled.x, scaled.y) == (4, 6), (scaled.x, scaled.y)
rounded = orca.host.Point(2, 3) * 1.5
assert (rounded.x, rounded.y) == (3, 5), (rounded.x, rounded.y)
print("ok")
