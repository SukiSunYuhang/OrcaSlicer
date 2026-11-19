# its_make_cube(20, 20, 20)：8 个顶点、12 个三角形，体积 8000 mm³。
import numpy as np

mesh = fixture_volume.mesh()
assert mesh.vertex_count() == 8
assert mesh.triangle_count() == 12
assert mesh.facets_count() == 12
assert mesh.is_empty() is False
assert mesh.is_manifold() is True
# its_volume 用 float，20³ 在这个网格上应当是 8000，允许浮点误差，不允许差一个数量级或变号。
assert abs(mesh.volume() - 8000.0) < 1e-2

vertices = mesh.vertices()
assert vertices.shape == (8, 3)
assert vertices.dtype == np.float32
assert vertices.flags.writeable is False
# 原始顶点 (20, 20, 0) 被 center_geometry_after_creation 减去中心 (10, 10, 10)。
assert vertices[0].tolist() == [10.0, 10.0, -10.0], vertices[0].tolist()
assert mesh.vertex(0) == (10.0, 10.0, -10.0), mesh.vertex(0)

triangles = mesh.triangles()
assert triangles.shape == (12, 3)
assert triangles.dtype == np.int32
assert triangles.flags.writeable is False
assert mesh.triangle(0) == (0, 1, 2)

normals = mesh.face_normals()
assert normals.shape == (12, 3)
# 底面 {0,1,2} 法线朝下，顶面 {4,5,6} 法线朝上。
assert np.allclose(normals[0], [0.0, 0.0, -1.0])
assert np.allclose(normals[2], [0.0, 0.0, 1.0])

box = mesh.bounding_box()
assert box.defined is True
assert box.min == (-10.0, -10.0, -10.0), box.min
assert box.max == (10.0, 10.0, 10.0), box.max

try:
    mesh.vertex(8)
except IndexError as error:
    assert "vertex index out of range" in str(error)
else:
    raise AssertionError("vertex() should reject an index past the last vertex")

try:
    mesh.triangle(12)
except IndexError as error:
    assert "triangle index out of range" in str(error)
else:
    raise AssertionError("triangle() should reject an index past the last triangle")
print("ok")
