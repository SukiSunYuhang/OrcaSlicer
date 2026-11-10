# Headless. Vertices are millimetres. Lists stand in for the numpy views.
import orca

mesh = orca.host.TriangleMesh(
    [(0, 0, 0), (1, 0, 0), (0, 1, 0), (0, 0, 1)],
    [(0, 1, 2), (0, 3, 1), (0, 2, 3), (1, 3, 2)],
)
print("vertex_count", mesh.vertex_count())
print("triangle_count", mesh.triangle_count())
print("facets_count", mesh.facets_count())
print("is_empty", mesh.is_empty())
print("vertices", len(mesh.vertices()))
print("triangles", len(mesh.triangles()))
print("face_normals", len(mesh.face_normals()))
print("vertex", mesh.vertex(0))
print("triangle", mesh.triangle(0))
print("volume", mesh.volume())
box = mesh.bounding_box()
print("bounding_box", box.defined, box.size)
print("is_manifold", mesh.is_manifold())
