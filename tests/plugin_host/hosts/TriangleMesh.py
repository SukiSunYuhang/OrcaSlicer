# Headless. The mesh is the copy returned by a model volume.
import orca

mesh = fixture_volume.mesh()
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
print("bounding_box", box.defined, len(box.size))
print("is_manifold", mesh.is_manifold())
