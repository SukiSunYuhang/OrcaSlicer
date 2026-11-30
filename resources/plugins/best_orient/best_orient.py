# /// script
# requires-python = ">=3.12"
# dependencies = ["numpy"]
# [tool.orcaslicer.plugin]
# name = "最佳打印角度"
# description = "全向搜索最佳打印姿态与智能 1 刀切件，在保证打印成功的前提下大幅减少支撑用料与表面印记，支持实时预览、一键切件平放、撤销与切片实测。"
# author = "Snapmaker"
# version = "1.1.0"
# ///

from __future__ import annotations

import base64
import json
import math
import os
import struct
import sys
import threading
import time
import traceback
import xml.etree.ElementTree as ET
import zipfile
import zlib
from dataclasses import dataclass, field
from typing import Any, Callable

import numpy as np

try:
    import orca
except ImportError:
    orca = None

if orca is not None:
    orca.request_permissions(threading=True)

_PANEL = None
_PANEL_LOCK = threading.Lock()
_JOB_LOCK = threading.Lock()
_JOB_CANCEL = threading.Event()
_JOB_RUNNING = False
_STATE: dict[str, Any] = {
    "object_id": None,
    "object_name": "",
    "original_rotation": None,  # (rx, ry, rz) radians
    "candidates": [],
    "baseline": None,
    "cut_candidates": [],
    "cut_baseline": None,
    "last_params": {},
}

# ---------------------------------------------------------------------------
# Exact Snapmaker Orca / Eigen Euler XYZ math: R = Rz(rz) @ Ry(ry) @ Rx(rx)
# Matches Slic3r::Geometry::assemble_transform in src/libslic3r/Geometry.cpp.
# ---------------------------------------------------------------------------


def euler_xyz_to_matrix(rx: float, ry: float, rz: float) -> np.ndarray:
    cx, sx = math.cos(rx), math.sin(rx)
    cy, sy = math.cos(ry), math.sin(ry)
    cz, sz = math.cos(rz), math.sin(rz)
    return np.array(
        [
            [cy * cz, cz * sx * sy - cx * sz, cx * cz * sy + sx * sz],
            [cy * sz, cx * cz + sx * sy * sz, cx * sy * sz - cz * sx],
            [-sy, cy * sx, cx * cy],
        ],
        dtype=np.float64,
    )


def matrix_to_euler_xyz(R: np.ndarray) -> tuple[float, float, float]:
    sy = max(-1.0, min(1.0, float(-R[2, 0])))
    ry = math.asin(sy)
    cy = math.cos(ry)
    if abs(cy) > 1e-6:
        rx = math.atan2(float(R[2, 1]), float(R[2, 2]))
        rz = math.atan2(float(R[1, 0]), float(R[0, 0]))
    else:
        rx = math.atan2(float(-R[1, 2]), float(R[1, 1]))
        rz = 0.0
    return (rx, ry, rz)


def _normalize(v: np.ndarray) -> np.ndarray:
    n = float(np.linalg.norm(v))
    if n < 1e-12:
        return np.array([0.0, 0.0, 1.0], dtype=np.float64)
    return v / n


def shortest_arc_rotation(u_from: np.ndarray, u_to: np.ndarray) -> np.ndarray:
    """Rotation matrix R such that R @ u_from == u_to with minimal twist."""
    a = _normalize(np.asarray(u_from, dtype=np.float64))
    b = _normalize(np.asarray(u_to, dtype=np.float64))
    dot = float(np.clip(np.dot(a, b), -1.0, 1.0))
    if dot > 1.0 - 1e-10:
        return np.eye(3, dtype=np.float64)
    if dot < -1.0 + 1e-10:
        # 180-degree rotation around an axis orthogonal to a.
        ortho = np.array([1.0, 0.0, 0.0], dtype=np.float64)
        if abs(a[0]) > 0.9:
            ortho = np.array([0.0, 1.0, 0.0], dtype=np.float64)
        axis = _normalize(np.cross(a, ortho))
        K = np.array(
            [
                [0.0, -axis[2], axis[1]],
                [axis[2], 0.0, -axis[0]],
                [-axis[1], axis[0], 0.0],
            ],
            dtype=np.float64,
        )
        return np.eye(3, dtype=np.float64) + 2.0 * (K @ K)
    axis = np.cross(a, b)
    s = float(np.linalg.norm(axis))
    axis = axis / s
    K = np.array(
        [
            [0.0, -axis[2], axis[1]],
            [axis[2], 0.0, -axis[0]],
            [-axis[1], axis[0], 0.0],
        ],
        dtype=np.float64,
    )
    return np.eye(3, dtype=np.float64) + s * K + (1.0 - dot) * (K @ K)


def up_vector_to_rotation_matrix(
    up_local: np.ndarray,
    ref_rotation: np.ndarray | None = None,
    align_xy_vertices: np.ndarray | None = None,
) -> np.ndarray:
    """Build rotation R (world_up = R @ up_local = [0, 0, 1]) minimizing visual jump."""
    z_world = np.array([0.0, 0.0, 1.0], dtype=np.float64)
    u = _normalize(up_local)
    if ref_rotation is not None:
        u_in_ref = ref_rotation @ u
        R = shortest_arc_rotation(u_in_ref, z_world) @ ref_rotation
    else:
        R = shortest_arc_rotation(u, z_world)

    # Optional Z-yaw snap if XY bounding box exceeds bed or can be cleanly aligned
    if align_xy_vertices is not None and len(align_xy_vertices) >= 3:
        pts_xy = (align_xy_vertices @ R[:2, :].T)
        # Keep ref yaw unless rotating 90 deg improves bed fit; handled separately if needed.
        _ = pts_xy
    return R


# ---------------------------------------------------------------------------
# Geometry helpers (2D Convex Hull, Point-in-Hull Signed Distance, Sampling)
# ---------------------------------------------------------------------------


def convex_hull_2d(points: np.ndarray) -> np.ndarray:
    """Monotone chain 2D convex hull. Returns CCW vertices (K, 2)."""
    if len(points) == 0:
        return np.zeros((0, 2), dtype=np.float64)
    # Quantize to 0.05 mm to deduplicate cleanly
    q = np.round(points * 20.0).astype(np.int64)
    _, unique_idx = np.unique(q, axis=0, return_index=True)
    pts = points[unique_idx]
    if len(pts) <= 2:
        return pts
    order = np.lexsort((pts[:, 1], pts[:, 0]))
    pts = pts[order]

    def cross(o, a, b):
        return (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0])

    lower: list[np.ndarray] = []
    for p in pts:
        while len(lower) >= 2 and cross(lower[-2], lower[-1], p) <= 0.0:
            lower.pop()
        lower.append(p)
    upper: list[np.ndarray] = []
    for p in reversed(pts):
        while len(upper) >= 2 and cross(upper[-2], upper[-1], p) <= 0.0:
            upper.pop()
        upper.append(p)
    hull = np.array(lower[:-1] + upper[:-1], dtype=np.float64)
    return hull


def polygon_area_2d(poly: np.ndarray) -> float:
    if len(poly) < 3:
        return 0.0
    x = poly[:, 0]
    y = poly[:, 1]
    return 0.5 * abs(float(np.dot(x, np.roll(y, -1)) - np.dot(y, np.roll(x, -1))))


def signed_distance_to_convex_hull(pt: np.ndarray, hull: np.ndarray) -> float:
    """Positive if pt is strictly inside CCW convex hull (margin in mm), negative if outside."""
    n = len(hull)
    if n == 0:
        return -1e6
    if n == 1:
        return -float(np.linalg.norm(pt - hull[0]))
    if n == 2:
        a, b = hull[0], hull[1]
        ab = b - a
        ab2 = float(np.dot(ab, ab))
        if ab2 < 1e-12:
            return -float(np.linalg.norm(pt - a))
        t = max(0.0, min(1.0, float(np.dot(pt - a, ab) / ab2)))
        return -float(np.linalg.norm(pt - (a + t * ab)))

    # For a CCW convex polygon, inward normal of edge (a -> b) is (-dy, dx) / len
    edges = np.roll(hull, -1, axis=0) - hull
    lengths = np.linalg.norm(edges, axis=1)
    valid = lengths > 1e-9
    if not np.any(valid):
        return -float(np.linalg.norm(pt - hull[0]))
    edges = edges[valid]
    lengths = lengths[valid]
    starts = hull[valid]
    inward_normals = np.column_stack((-edges[:, 1] / lengths, edges[:, 0] / lengths))
    # Signed distance to each half-space (positive = inside)
    signed_d = np.einsum("ij,ij->i", pt[None, :] - starts, inward_normals)
    min_d = float(np.min(signed_d))
    if min_d >= 0.0:
        return min_d
    # Outside: compute exact negative Euclidean distance to closest hull edge
    rel = pt[None, :] - starts
    t = np.clip(np.einsum("ij,ij->i", rel, edges) / (lengths * lengths), 0.0, 1.0)
    proj = starts + t[:, None] * edges
    dist = float(np.min(np.linalg.norm(pt[None, :] - proj, axis=1)))
    return -dist


def fibonacci_sphere(n: int) -> np.ndarray:
    """Generate n nearly uniform unit vectors on S^2."""
    idx = np.arange(n, dtype=np.float64) + 0.5
    phi = np.arccos(1.0 - 2.0 * idx / n)
    theta = math.pi * (1.0 + 5.0 ** 0.5) * idx
    x = np.sin(phi) * np.cos(theta)
    y = np.sin(phi) * np.sin(theta)
    z = np.cos(phi)
    return np.column_stack((x, y, z))


def tangent_basis(u: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
    u = _normalize(u)
    ref = np.array([1.0, 0.0, 0.0], dtype=np.float64) if abs(u[0]) < 0.85 else np.array([0.0, 1.0, 0.0], dtype=np.float64)
    t1 = _normalize(np.cross(u, ref))
    t2 = _normalize(np.cross(u, t1))
    return t1, t2


def deduplicate_directions(dirs: np.ndarray, min_angle_deg: float = 1.5) -> np.ndarray:
    """Keep index 0 intact and filter subsequent directions closer than min_angle_deg."""
    cos_lim = math.cos(math.radians(min_angle_deg))
    kept: list[np.ndarray] = []
    for d in dirs:
        u = _normalize(d)
        if not kept:
            kept.append(u)
            continue
        dots = np.dot(np.asarray(kept), u)
        if float(np.max(dots)) < cos_lim:
            kept.append(u)
    return np.asarray(kept, dtype=np.float64)


# ---------------------------------------------------------------------------
# Mesh preprocessing & Two-stage Physical Orientation Optimizer
# ---------------------------------------------------------------------------


@dataclass
class OrientConfig:
    overhang_angle_deg: float = 30.0
    strategy: str = "balanced"  # balanced | min_support | min_scar | fast_print
    precision: str = "standard"  # fast | standard | fine
    build_plate_only: bool = True
    critical_regions_mode: bool = False  # optimize specifically for support_critical_regions_only=1
    bed_size_xy: tuple[float, float] = (250.0, 250.0)
    max_height_mm: float = 270.0
    first_layer_mm: float = 0.35
    top_k: int = 5
    layer_height_mm: float = 0.20
    nozzle_diameter_mm: float = 0.40
    filament_type: str = "PLA"


@dataclass
class OrientationCandidate:
    rank: int
    label: str
    is_current: bool
    up_local: np.ndarray
    rotation_matrix: np.ndarray
    euler_rad: tuple[float, float, float]
    euler_deg: tuple[float, float, float]
    score: float
    support_volume_mm3: float
    overhang_area_mm2: float
    bed_overhang_area_mm2: float
    self_shadow_area_mm2: float
    exterior_ovh_area_mm2: float
    bed_contact_area_mm2: float
    base_hull_area_mm2: float
    com_margin_mm: float
    height_mm: float
    size_mm: tuple[float, float, float]
    island_count: int
    fits_bed: bool
    stability_score: float
    stability_label: str
    brim_suggested: bool
    recommended_threshold_deg: int = 30
    threshold_reason: str = ""
    flat_steep_area_mm2: float = 0.0
    max_flat_patch_mm2: float = 0.0
    critical_only_recommend: bool = False
    critical_only_level: str = "caution"  # recommended | caution | not_recommended
    critical_only_label: str = ""
    critical_only_reason: str = ""
    critical_risk_zs: list[float] = field(default_factory=list)
    heatmap: dict[str, Any] = field(default_factory=dict)

    def to_dict(self, baseline: "OrientationCandidate | None" = None) -> dict[str, Any]:
        sup_cm3 = self.support_volume_mm3 / 1000.0
        ovh_cm2 = self.overhang_area_mm2 / 100.0
        shadow_cm2 = self.self_shadow_area_mm2 / 100.0
        ext_cm2 = self.exterior_ovh_area_mm2 / 100.0
        bed_cm2 = self.bed_contact_area_mm2 / 100.0
        hull_cm2 = self.base_hull_area_mm2 / 100.0
        d_sup = None
        d_ovh = None
        d_h = None
        if baseline is not None:
            if baseline.support_volume_mm3 > 1e-3:
                d_sup = (self.support_volume_mm3 - baseline.support_volume_mm3) / baseline.support_volume_mm3 * 100.0
            else:
                d_sup = 0.0
            if baseline.overhang_area_mm2 > 1e-3:
                d_ovh = (self.overhang_area_mm2 - baseline.overhang_area_mm2) / baseline.overhang_area_mm2 * 100.0
            else:
                d_ovh = 0.0
            if baseline.height_mm > 1e-3:
                d_h = (self.height_mm - baseline.height_mm) / baseline.height_mm * 100.0
            else:
                d_h = 0.0
        return {
            "rank": self.rank,
            "label": self.label,
            "is_current": self.is_current,
            "euler_rad": [round(x, 6) for x in self.euler_rad],
            "euler_deg": [round(x, 1) for x in self.euler_deg],
            "score": round(self.score, 4),
            "support_cm3": round(sup_cm3, 2),
            "support_grams": round(sup_cm3 * 0.35 * 1.24, 1),  # tree/sparse effective fill ~35%
            "overhang_cm2": round(ovh_cm2, 2),
            "self_shadow_cm2": round(shadow_cm2, 2),
            "exterior_ovh_cm2": round(ext_cm2, 2),
            "bed_contact_cm2": round(bed_cm2, 2),
            "base_hull_cm2": round(hull_cm2, 2),
            "com_margin_mm": round(self.com_margin_mm, 1),
            "height_mm": round(self.height_mm, 1),
            "size_mm": [round(x, 1) for x in self.size_mm],
            "island_count": int(self.island_count),
            "fits_bed": bool(self.fits_bed),
            "stability_score": round(self.stability_score, 0),
            "stability_label": self.stability_label,
            "brim_suggested": bool(self.brim_suggested),
            "recommended_threshold_deg": int(self.recommended_threshold_deg),
            "threshold_reason": self.threshold_reason,
            "flat_steep_cm2": round(self.flat_steep_area_mm2 / 100.0, 2),
            "max_flat_patch_mm2": round(self.max_flat_patch_mm2, 1),
            "critical_only_recommend": bool(self.critical_only_recommend),
            "critical_only_level": self.critical_only_level,
            "critical_only_label": self.critical_only_label,
            "critical_only_reason": self.critical_only_reason,
            "critical_risk_zs": [round(z, 1) for z in self.critical_risk_zs],
            "delta_support_pct": None if d_sup is None else round(d_sup, 1),
            "delta_overhang_pct": None if d_ovh is None else round(d_ovh, 1),
            "delta_height_pct": None if d_h is None else round(d_h, 1),
            "heatmap": self.heatmap,
        }


class MeshPreprocess:
    """Precomputed geometry arrays for fast vectorized orientation search."""

    def __init__(self, vertices: np.ndarray, triangles: np.ndarray):
        self.vertices = np.asarray(vertices, dtype=np.float32)
        self.triangles = np.asarray(triangles, dtype=np.int32)
        self.vertex_count = int(len(self.vertices))
        self.triangle_count = int(len(self.triangles))
        if self.triangle_count == 0 or self.vertex_count == 0:
            raise ValueError("模型不包含有效三角面片")

        v0 = self.vertices[self.triangles[:, 0]].astype(np.float64)
        v1 = self.vertices[self.triangles[:, 1]].astype(np.float64)
        v2 = self.vertices[self.triangles[:, 2]].astype(np.float64)

        cross = np.cross(v1 - v0, v2 - v0)
        norm_len = np.linalg.norm(cross, axis=1)
        valid = norm_len > 1e-8
        if not np.any(valid):
            raise ValueError("模型所有三角面片均退化")

        v0 = v0[valid]
        v1 = v1[valid]
        v2 = v2[valid]
        cross = cross[valid]
        norm_len = norm_len[valid]
        self.valid_triangles = self.triangles[valid]

        self.areas = (0.5 * norm_len).astype(np.float32)
        self.normals = (cross / norm_len[:, None]).astype(np.float32)
        self.centroids = ((v0 + v1 + v2) / 3.0).astype(np.float32)
        self.total_area = float(np.sum(self.areas, dtype=np.float64))

        # Exact Center of Mass via signed tetrahedron volumes (fallback to area centroid)
        # Shift by mean vertex first for numerical stability.
        origin = np.mean(self.vertices.astype(np.float64), axis=0)
        p0 = v0 - origin
        p1 = v1 - origin
        p2 = v2 - origin
        signed_vols = np.einsum("ij,ij->i", p0, np.cross(p1, p2)) / 6.0
        vol_sum = float(np.sum(signed_vols))
        if abs(vol_sum) > 1e-3:
            tet_centroids = (p0 + p1 + p2) * 0.25
            self.com = origin + np.sum(tet_centroids * signed_vols[:, None], axis=0) / vol_sum
            self.volume_mm3 = abs(vol_sum)
        else:
            self.com = np.sum(self.centroids.astype(np.float64) * self.areas[:, None], axis=0) / max(self.total_area, 1e-9)
            self.volume_mm3 = 0.0

        # Bounding scale
        vmin = np.min(self.vertices, axis=0).astype(np.float64)
        vmax = np.max(self.vertices, axis=0).astype(np.float64)
        self.bbox_diag = float(np.linalg.norm(vmax - vmin))
        self.char_len = max(self.bbox_diag * 0.5, 10.0)

        # Exteriority score in [0.25, 1.0]: distinguishes outer visible skin from deep inner cavities
        self.ext_weights = self._compute_exteriority(self.centroids, self.normals, self.com)

        # PCA principal axes of area-weighted centroids
        centered = self.centroids.astype(np.float64) - self.com[None, :]
        w = self.areas.astype(np.float64) / max(self.total_area, 1e-9)
        cov = (centered * w[:, None]).T @ centered
        _, eigvecs = np.linalg.eigh(cov)
        self.pca_axes = eigvecs.T  # 3 unit vectors

        # Dominant flat-face normals (area accumulation on quantized normals)
        self.dominant_normals = self._extract_dominant_normals(max_dirs=14)

        # Build stratified sample sets for Stage 1 (coarse) and Stage 2 (high-res)
        self.coarse_idx, self.coarse_scale = self._stratified_sample(max_faces=22000)
        self.fine_idx, self.fine_scale = self._stratified_sample(max_faces=65000)

        # Sample vertices for fast projection bounds & convex footprint
        if self.vertex_count > 24000:
            step = max(1, self.vertex_count // 24000)
            self.sample_verts = self.vertices[::step].astype(np.float32)
        else:
            self.sample_verts = self.vertices

        # Precompute per-triangle vertex matrices for Stage 1 subset (accurate z_max per tri)
        ci = self.coarse_idx
        self.c_normals = self.normals[ci]
        self.c_centroids = self.centroids[ci]
        self.c_areas = (self.areas[ci] * self.coarse_scale).astype(np.float32)
        self.c_ext = self.ext_weights[ci]
        # Store vertex indices of coarse triangles for z_max check
        self.c_v0 = self.vertices[self.valid_triangles[ci, 0]]
        self.c_v1 = self.vertices[self.valid_triangles[ci, 1]]
        self.c_v2 = self.vertices[self.valid_triangles[ci, 2]]

    def _compute_exteriority(self, centroids: np.ndarray, normals: np.ndarray, com: np.ndarray) -> np.ndarray:
        """Fast geometric outer-surface vs inner-cavity weight in [0.25, 1.0]."""
        # 1) Radial alignment from CoM
        rel = centroids.astype(np.float32) - com.astype(np.float32)[None, :]
        dist = np.linalg.norm(rel, axis=1, keepdims=True)
        radial = rel / np.maximum(dist, 1e-5)
        radial_dot = np.einsum("ij,ij->i", normals, radial)  # [-1, 1]
        radial_score = np.clip((radial_dot + 0.35) / 1.35, 0.0, 1.0)

        # 2) Proximity to 26-direction outer shell envelope
        dirs26 = []
        for dx in (-1.0, 0.0, 1.0):
            for dy in (-1.0, 0.0, 1.0):
                for dz in (-1.0, 0.0, 1.0):
                    if dx == 0.0 and dy == 0.0 and dz == 0.0:
                        continue
                    v = np.array([dx, dy, dz], dtype=np.float32)
                    dirs26.append(v / np.linalg.norm(v))
        D26 = np.asarray(dirs26, dtype=np.float32)  # (26, 3)
        proj = centroids @ D26.T  # (M, 26)
        pmax = np.max(proj, axis=0)
        pmin = np.min(proj, axis=0)
        span = np.maximum(pmax - pmin, 1e-4)
        # How close each face is to the outer envelope along the direction closest to its normal
        best_d = np.argmax(normals @ D26.T, axis=1)
        idx = np.arange(len(centroids))
        shell_ratio = (proj[idx, best_d] - pmin[best_d]) / span[best_d]
        shell_score = np.clip((shell_ratio - 0.25) / 0.75, 0.0, 1.0)

        return (0.25 + 0.75 * (0.55 * radial_score + 0.45 * shell_score)).astype(np.float32)

    def _extract_dominant_normals(self, max_dirs: int = 14) -> np.ndarray:
        """Find largest planar normal clusters (important for flat-bottom parts)."""
        q = np.round(self.normals * 50.0).astype(np.int32)
        uniq, inv = np.unique(q, axis=0, return_inverse=True)
        area_sums = np.bincount(inv, weights=self.areas.astype(np.float64))
        order = np.argsort(area_sums)[::-1]
        dirs = []
        for k in order[: max_dirs * 2]:
            # Only trust cluster if it carries meaningful flat area (>0.3% of total)
            if area_sums[k] < self.total_area * 0.003 and len(dirs) >= 4:
                break
            mask = inv == k
            avg_n = np.sum(self.normals[mask].astype(np.float64) * self.areas[mask, None], axis=0)
            nrm = float(np.linalg.norm(avg_n))
            if nrm > 1e-9:
                # Placing that face on the bed means UP = -normal
                dirs.append(-(avg_n / nrm))
            if len(dirs) >= max_dirs:
                break
        if not dirs:
            return np.zeros((0, 3), dtype=np.float64)
        return np.asarray(dirs, dtype=np.float64)

    def _stratified_sample(self, max_faces: int) -> tuple[np.ndarray, float]:
        m = len(self.areas)
        if m <= max_faces:
            return np.arange(m, dtype=np.int32), 1.0
        # Keep top 20% largest faces + deterministic uniform stride over the rest
        n_top = max_faces // 5
        n_rest = max_faces - n_top
        top_idx = np.argpartition(self.areas, -n_top)[-n_top:]
        mask = np.ones(m, dtype=bool)
        mask[top_idx] = False
        rest_all = np.flatnonzero(mask)
        stride_idx = rest_all[np.linspace(0, len(rest_all) - 1, n_rest, dtype=np.int64)]
        chosen = np.concatenate([top_idx, stride_idx]).astype(np.int32)
        chosen.sort()
        sampled_area = float(np.sum(self.areas[chosen], dtype=np.float64))
        scale = self.total_area / max(sampled_area, 1e-9)
        return chosen, float(scale)


class OrientationOptimizer:
    """Two-stage global + Z-buffer orientation optimizer."""

    def __init__(self, prep: MeshPreprocess, current_rotation: tuple[float, float, float], config: OrientConfig):
        self.prep = prep
        self.config = config
        self.R_cur = euler_xyz_to_matrix(*current_rotation)
        self.u_cur = _normalize(self.R_cur.T @ np.array([0.0, 0.0, 1.0], dtype=np.float64))
        self.cos_thresh = -math.cos(math.radians(config.overhang_angle_deg))

    def _stage1_eval_batch(self, dirs: np.ndarray) -> list[dict[str, float]]:
        """Vectorized fast geometric screening over candidate up vectors."""
        p = self.prep
        cfg = self.config
        cos_t = float(self.cos_thresh)
        denom = max(1.0 + cos_t, 0.05)

        U = dirs.astype(np.float32)  # (K, 3)
        # Vertex min/max Z per direction
        v_z = p.sample_verts @ U.T  # (Nv, K)
        z_min = np.min(v_z, axis=0)  # (K,)
        z_max = np.max(v_z, axis=0)  # (K,)
        heights = (z_max - z_min).astype(np.float64)

        # Face projections
        nz = p.c_normals @ U.T  # (Mc, K)
        zc = p.c_centroids @ U.T  # (Mc, K)
        # Approximate triangle max Z from its 3 vertices
        zt0 = p.c_v0 @ U.T
        zt1 = p.c_v1 @ U.T
        zt2 = p.c_v2 @ U.T
        tri_zmax = np.maximum(np.maximum(zt0, zt1), zt2)
        tri_zmin = np.minimum(np.minimum(zt0, zt1), zt2)

        areas = p.c_areas[:, None]  # (Mc, 1)
        ext = p.c_ext[:, None]  # (Mc, 1)

        # Bed contact (flat first layer + near-bed organic footprint)
        on_bed = tri_zmax <= (z_min[None, :] + cfg.first_layer_mm)
        near_bed = tri_zmin <= (z_min[None, :] + 1.2)
        bed_area = np.sum(np.where(on_bed, areas, 0.0), axis=0, dtype=np.float64)
        near_bed_area = np.sum(np.where(near_bed & (nz < -0.25), areas * np.maximum(0.0, -nz), 0.0), axis=0, dtype=np.float64)

        # Overhang faces (strictly above first layer)
        is_ovh = (nz < cos_t) & (~on_bed) & (tri_zmax > (z_min[None, :] + cfg.first_layer_mm))
        # Severity weight: 0.35 at threshold up to 1.35 at horizontal ceiling (nz=-1)
        sev_raw = np.clip((cos_t - nz) / denom, 0.0, 1.0)
        severity = np.where(is_ovh, 0.35 + (sev_raw ** 0.75), 0.0)

        h_above = np.maximum(0.0, zc - z_min[None, :])
        proj_down = np.maximum(0.0, -nz)

        ovh_area = np.sum(np.where(is_ovh, areas, 0.0), axis=0, dtype=np.float64)
        sev_area = np.sum(areas * severity, axis=0, dtype=np.float64)
        sup_vol = np.sum(areas * proj_down * h_above * np.where(is_ovh, 0.55 + 0.45 * (sev_raw ** 0.6), 0.0), axis=0, dtype=np.float64)
        ext_ovh = np.sum(np.where(is_ovh, areas * ext, 0.0), axis=0, dtype=np.float64)
        # Near-horizontal flat overhangs (< 18 deg from horizontal): dangerous if critical_regions_only=1
        cos_flat = -math.cos(math.radians(18.0))
        is_flat_steep = (nz < cos_flat) & (~on_bed) & (tri_zmax > (z_min[None, :] + cfg.first_layer_mm))
        flat_steep_area = np.sum(np.where(is_flat_steep, areas, 0.0), axis=0, dtype=np.float64)

        # Quick CoM horizontal offset relative to near-bed vertices (stability proxy)
        results: list[dict[str, float]] = []
        com32 = p.com.astype(np.float64)
        bed_tol = 2.0
        for k in range(len(dirs)):
            u = dirs[k].astype(np.float64)
            # Base vertices within 2mm of bed
            base_mask = v_z[:, k] <= (z_min[k] + bed_tol)
            base_pts = p.sample_verts[base_mask].astype(np.float64)
            if len(base_pts) >= 3:
                t1, t2 = tangent_basis(u)
                bx = base_pts @ t1
                by = base_pts @ t2
                cx = float(np.dot(com32, t1))
                cy = float(np.dot(com32, t2))
                base_span = max(float(np.max(bx) - np.min(bx)), float(np.max(by) - np.min(by)), 1.0)
                base_r = max(0.5 * math.hypot(float(np.max(bx) - np.min(bx)), float(np.max(by) - np.min(by))), 1.0)
                com_dist = math.hypot(cx - float(np.mean(bx)), cy - float(np.mean(by)))
                com_ratio = com_dist / base_r
                aspect = heights[k] / max(base_span, 2.0)
            else:
                base_r = 1.0
                com_ratio = 2.5
                aspect = heights[k] / 2.0

            results.append(
                {
                    "sup_vol": float(sup_vol[k]),
                    "ovh_area": float(ovh_area[k]),
                    "sev_area": float(sev_area[k]),
                    "ext_ovh": float(ext_ovh[k]),
                    "flat_steep": float(flat_steep_area[k]),
                    "bed_area": float(bed_area[k]),
                    "near_bed_area": float(near_bed_area[k]),
                    "height": float(heights[k]),
                    "com_ratio": float(com_ratio),
                    "aspect": float(aspect),
                    "base_r": float(base_r),
                }
            )
        return results

    def _stage1_score(self, m: dict[str, float], ref_vol: float, ref_area: float, ref_h: float) -> float:
        cfg = self.config
        v_norm = m["sup_vol"] / max(ref_vol, 100.0)
        a_norm = m["sev_area"] / max(ref_area, 10.0)
        e_norm = m["ext_ovh"] / max(ref_area, 10.0)
        f_norm = m["flat_steep"] / max(ref_area * 0.4, 10.0)
        h_norm = m["height"] / max(ref_h, 10.0)

        # Print-success stability penalty (always active, strongest in 'balanced' or critical_regions_mode)
        eff_base = m["bed_area"] + 0.45 * m["near_bed_area"]
        base_penalty = 1.0 / (1.0 + eff_base / 120.0)  # 0 when large base, ~1 when pinpoint
        tip_penalty = max(0.0, m["com_ratio"] - 0.65) * 1.4 + max(0.0, m["aspect"] - 2.8) * 0.25
        height_overflow = 50.0 if m["height"] > cfg.max_height_mm else 0.0

        if cfg.critical_regions_mode:
            # When support_critical_regions_only=1, eliminating <18deg flat ceilings + keeping strong
            # standalone stability matters most, while still cutting support volume.
            return (
                0.34 * f_norm
                + 0.28 * v_norm
                + 0.14 * e_norm
                + 0.08 * h_norm
                + 0.36 * base_penalty
                + 0.45 * tip_penalty
                + height_overflow
            )

        if cfg.strategy == "min_support":
            return 0.62 * v_norm + 0.28 * a_norm + 0.14 * base_penalty + 0.18 * tip_penalty + height_overflow
        if cfg.strategy == "min_scar":
            return 0.25 * v_norm + 0.20 * a_norm + 0.55 * e_norm + 0.22 * base_penalty + 0.22 * tip_penalty + height_overflow
        if cfg.strategy == "fast_print":
            return 0.45 * v_norm + 0.18 * a_norm + 0.38 * h_norm + 0.20 * base_penalty + 0.22 * tip_penalty + height_overflow
        # Default: 'balanced' (print success first, then minimize supports)
        return (
            0.46 * v_norm
            + 0.22 * a_norm
            + 0.14 * e_norm
            + 0.10 * h_norm
            + 0.28 * base_penalty
            + 0.35 * tip_penalty
            + height_overflow
        )

    def _stage2_detailed_eval(
        self,
        up_local: np.ndarray,
        is_current: bool = False,
        rank: int = 0,
        label: str = "",
    ) -> OrientationCandidate:
        """High-resolution 2D Z-buffer self-shadowing, island & stability evaluation."""
        p = self.prep
        cfg = self.config

        if is_current:
            R = self.R_cur.copy()
        else:
            R = up_vector_to_rotation_matrix(up_local, ref_rotation=self.R_cur)
        euler_rad = matrix_to_euler_xyz(R)
        euler_deg = tuple(math.degrees(x) for x in euler_rad)

        # Rotate sampled high-res triangles & vertices
        R32 = R.astype(np.float32)
        fi = p.fine_idx
        f_scale = p.fine_scale
        C_rot = p.centroids[fi] @ R32.T  # (Mf, 3)
        N_rot = p.normals[fi] @ R32.T  # (Mf, 3)
        A_f = (p.areas[fi] * f_scale).astype(np.float64)
        E_f = p.ext_weights[fi].astype(np.float64)

        V_rot = p.sample_verts @ R32.T
        vmin = np.min(V_rot, axis=0).astype(np.float64)
        vmax = np.max(V_rot, axis=0).astype(np.float64)
        size_mm = (float(vmax[0] - vmin[0]), float(vmax[1] - vmin[1]), float(vmax[2] - vmin[2]))
        height_mm = size_mm[2]

        # Shift Z so lowest point sits at Z = 0
        z_shift = float(vmin[2])
        C_rot[:, 2] -= z_shift
        V_rot[:, 2] -= z_shift
        com_rot = R @ p.com
        com_rot[2] -= z_shift

        # Check build volume fit (allowing a 90-degree Z-yaw if needed)
        bed_x, bed_y = cfg.bed_size_xy
        fits_direct = size_mm[0] <= bed_x and size_mm[1] <= bed_y and height_mm <= cfg.max_height_mm
        fits_yaw90 = size_mm[1] <= bed_x and size_mm[0] <= bed_y and height_mm <= cfg.max_height_mm
        if not fits_direct and fits_yaw90 and not is_current:
            Rz90 = euler_xyz_to_matrix(0.0, 0.0, math.pi * 0.5)
            R = Rz90 @ R
            euler_rad = matrix_to_euler_xyz(R)
            euler_deg = tuple(math.degrees(x) for x in euler_rad)
            size_mm = (size_mm[1], size_mm[0], size_mm[2])
            fits_direct = True
        fits_bed = bool(fits_direct or fits_yaw90)

        # True bottom contact & 2D convex hull stability
        nz = N_rot[:, 2].astype(np.float64)
        cz = C_rot[:, 2].astype(np.float64)
        on_bed_faces = (cz <= cfg.first_layer_mm + 0.15) & (nz < -0.5)
        bed_contact_area = float(np.sum(A_f[on_bed_faces]))

        base_verts_1 = V_rot[V_rot[:, 2] <= 1.2][:, :2].astype(np.float64)
        if len(base_verts_1) < 3:
            base_verts_1 = V_rot[V_rot[:, 2] <= max(2.5, height_mm * 0.04)][:, :2].astype(np.float64)
        hull = convex_hull_2d(base_verts_1)
        base_hull_area = polygon_area_2d(hull)
        com_margin_mm = signed_distance_to_convex_hull(com_rot[:2], hull)

        # Build 2D XY grid for self-shadowing & overhang island analysis
        span_x = max(size_mm[0], 1.0)
        span_y = max(size_mm[1], 1.0)
        cell_mm = max(1.2, max(span_x, span_y) / 140.0)
        nx = max(4, min(160, int(math.ceil(span_x / cell_mm)) + 1))
        ny = max(4, min(160, int(math.ceil(span_y / cell_mm)) + 1))

        gx = np.clip(((C_rot[:, 0] - vmin[0]) / cell_mm).astype(np.int32), 0, nx - 1)
        gy = np.clip(((C_rot[:, 1] - vmin[1]) / cell_mm).astype(np.int32), 0, ny - 1)
        flat_idx = gy * nx + gx
        n_cells = nx * ny

        # Track lowest upward-facing model surface in each XY cell (potential support landing surface)
        # Any upward-facing face (nz > 0.15) at z > 0.35 can block a support column from above!
        up_mask = (nz > 0.15) & (cz > 0.35)
        min_up_z = np.full(n_cells, np.inf, dtype=np.float64)
        if np.any(up_mask):
            np.minimum.at(min_up_z, flat_idx[up_mask], cz[up_mask])

        # Also track lowest downward-facing face to identify lowest surface per cell
        is_ovh = (nz < self.cos_thresh) & (cz > cfg.first_layer_mm + 0.15)
        ovh_idx = np.flatnonzero(is_ovh)

        ovh_area = 0.0
        bed_ovh_area = 0.0
        shadow_area = 0.0
        ext_ovh_area = 0.0
        sup_vol = 0.0
        island_count = 0

        ovh_grid_vol = np.zeros(n_cells, dtype=np.float64)
        ovh_grid_mask = np.zeros((ny, nx), dtype=bool)
        ovh_grid_shadow = np.zeros((ny, nx), dtype=bool)
        model_footprint = np.zeros((ny, nx), dtype=bool)
        model_footprint[gy, gx] = True

        if len(ovh_idx) > 0:
            o_areas = A_f[ovh_idx]
            o_nz = nz[ovh_idx]
            o_z = cz[ovh_idx]
            o_ext = E_f[ovh_idx]
            o_cell = flat_idx[ovh_idx]
            o_gx = gx[ovh_idx]
            o_gy = gy[ovh_idx]

            # Is there solid model surface below this overhang face?
            below_z = min_up_z[o_cell]
            is_shadowed = (below_z < (o_z - 0.6))

            denom = max(1.0 + self.cos_thresh, 0.05)
            sev = np.clip((self.cos_thresh - o_nz) / denom, 0.0, 1.0)
            proj_a = o_areas * np.maximum(0.0, -o_nz)

            # Support column height:
            # - If direct to bed: column goes from o_z down to 0.
            # - If shadowed (model below):
            #   * build_plate_only=True: tree support must route around from bed -> ~1.35 * o_z
            #   * build_plate_only=False: column lands on model below -> (o_z - below_z), plus scar penalty
            if cfg.build_plate_only:
                col_h = np.where(is_shadowed, o_z * 1.35, o_z)
            else:
                col_h = np.where(is_shadowed, np.maximum(0.5, o_z - below_z), o_z)

            face_vol = proj_a * col_h * (0.55 + 0.45 * (sev ** 0.6))
            ovh_area = float(np.sum(o_areas))
            shadow_area = float(np.sum(o_areas[is_shadowed]))
            bed_ovh_area = ovh_area - shadow_area
            ext_ovh_area = float(np.sum(o_areas * o_ext))
            sup_vol = float(np.sum(face_vol))

            np.add.at(ovh_grid_vol, o_cell, face_vol)
            ovh_grid_mask[o_gy, o_gx] = True
            ovh_grid_shadow[o_gy[is_shadowed], o_gx[is_shadowed]] = True

            # Count disconnected overhang islands (8-connected components on grid)
            island_count = self._count_islands(ovh_grid_mask)

        # Compute printability & stability score (0..100)
        eff_base_r = math.sqrt(max(base_hull_area, 0.0) / math.pi)
        aspect_ratio = height_mm / max(2.0 * eff_base_r, 4.0)

        stab = 100.0
        # Penalize if CoM lies outside base hull
        if com_margin_mm < 0.0:
            stab -= min(48.0, abs(com_margin_mm) * 2.2)
        elif com_margin_mm < 5.0:
            stab -= (5.0 - com_margin_mm) * 2.5
        # Penalize tiny base footprint
        if bed_contact_area < 25.0 and base_hull_area < 150.0:
            stab -= 22.0
        elif bed_contact_area < 10.0:
            stab -= 10.0
        # Penalize tall slender tower
        if aspect_ratio > 2.2:
            stab -= min(25.0, (aspect_ratio - 2.2) * 8.0)
        # Penalize many floating islands
        if island_count > 6:
            stab -= min(18.0, (island_count - 6) * 1.4)
        # Penalize heavy self-shadowed overhangs when build_plate_only is enabled
        if cfg.build_plate_only and ovh_area > 1e-3:
            shadow_frac = shadow_area / ovh_area
            if shadow_frac > 0.35:
                stab -= min(15.0, (shadow_frac - 0.35) * 25.0)
        if not fits_bed:
            stab = 0.0
        stab = max(0.0, min(100.0, stab))

        brim_suggested = bool(bed_contact_area < 60.0 or com_margin_mm < 4.0 or aspect_ratio > 2.0)
        if not fits_bed:
            stability_label = "超出打印尺寸"
        elif stab >= 80.0:
            stability_label = "稳健"
        elif stab >= 62.0:
            stability_label = "良好"
        elif stab >= 42.0:
            stability_label = "建议加 Brim"
        else:
            stability_label = "倾倒风险高"

        # Build compact 28x28 top-down heatmap thumbnail for the UI card
        heatmap = self._build_heatmap_thumbnail(model_footprint, ovh_grid_vol.reshape((ny, nx)), ovh_grid_shadow, nx, ny)
        rec_deg, rec_reason = self._recommend_threshold_angle(nz, cz, A_f, island_count)
        crit = self._assess_critical_regions_only(
            nz, cz, A_f, gx, gy, nx, ny, cell_mm, stab, island_count
        )

        return OrientationCandidate(
            rank=rank,
            label=label,
            is_current=is_current,
            up_local=_normalize(up_local),
            rotation_matrix=R,
            euler_rad=euler_rad,
            euler_deg=euler_deg,
            score=0.0,
            support_volume_mm3=sup_vol,
            overhang_area_mm2=ovh_area,
            bed_overhang_area_mm2=bed_ovh_area,
            self_shadow_area_mm2=shadow_area,
            exterior_ovh_area_mm2=ext_ovh_area,
            bed_contact_area_mm2=bed_contact_area,
            base_hull_area_mm2=base_hull_area,
            com_margin_mm=com_margin_mm,
            height_mm=height_mm,
            size_mm=size_mm,
            island_count=island_count,
            fits_bed=fits_bed,
            stability_score=stab,
            stability_label=stability_label,
            brim_suggested=brim_suggested,
            recommended_threshold_deg=rec_deg,
            threshold_reason=rec_reason,
            flat_steep_area_mm2=crit["flat_steep_area_mm2"],
            max_flat_patch_mm2=crit["max_flat_patch_mm2"],
            critical_only_recommend=crit["recommend"],
            critical_only_level=crit["level"],
            critical_only_label=crit["label"],
            critical_only_reason=crit["reason"],
            critical_risk_zs=crit["risk_zs"],
            heatmap=heatmap,
        )

    def _assess_critical_regions_only(
        self,
        nz: np.ndarray,
        cz: np.ndarray,
        areas: np.ndarray,
        gx: np.ndarray,
        gy: np.ndarray,
        nx: int,
        ny: int,
        cell_mm: float,
        stability_score: float,
        island_count: int,
    ) -> dict[str, Any]:
        """Assess safety of enabling support_critical_regions_only=1 for this orientation."""
        cfg = self.config
        cos_flat = -math.cos(math.radians(18.0))  # < 18 deg from horizontal = dangerous without support
        flat_mask = (nz < cos_flat) & (cz > cfg.first_layer_mm + 0.25)
        flat_idx = np.flatnonzero(flat_mask)
        flat_area = float(np.sum(areas[flat_idx])) if len(flat_idx) > 0 else 0.0

        # Cluster flat overhang faces on 2D XY grid (and track representative Z height per patch)
        max_patch_mm2 = 0.0
        patch_list: list[tuple[float, float]] = []  # (area_mm2, mean_z)
        if len(flat_idx) > 0:
            grid_area = np.zeros((ny, nx), dtype=np.float64)
            grid_zsum = np.zeros((ny, nx), dtype=np.float64)
            np.add.at(grid_area, (gy[flat_idx], gx[flat_idx]), areas[flat_idx])
            np.add.at(grid_zsum, (gy[flat_idx], gx[flat_idx]), areas[flat_idx] * cz[flat_idx])
            active = grid_area > 0.2
            visited = np.zeros((ny, nx), dtype=bool)
            ys, xs = np.nonzero(active)
            for y0, x0 in zip(ys.tolist(), xs.tolist()):
                if visited[y0, x0]:
                    continue
                stack = [(y0, x0)]
                visited[y0, x0] = True
                p_area = 0.0
                p_zsum = 0.0
                while stack:
                    cy, cx = stack.pop()
                    p_area += grid_area[cy, cx]
                    p_zsum += grid_zsum[cy, cx]
                    for dy in (-1, 0, 1):
                        ny_i = cy + dy
                        if ny_i < 0 or ny_i >= ny:
                            continue
                        for dx in (-1, 0, 1):
                            nx_i = cx + dx
                            if 0 <= nx_i < nx and active[ny_i, nx_i] and not visited[ny_i, nx_i]:
                                visited[ny_i, nx_i] = True
                                stack.append((ny_i, nx_i))
                if p_area >= 12.0:
                    patch_list.append((p_area, p_zsum / max(p_area, 1e-6)))
                    if p_area > max_patch_mm2:
                        max_patch_mm2 = p_area

        patch_list.sort(key=lambda item: item[0], reverse=True)
        # Collect up to 3 distinct Z heights of largest flat overhang patches (spaced >= 6mm apart)
        risk_zs: list[float] = []
        for pa, pz in patch_list:
            if pa < 30.0:
                break
            if all(abs(pz - rz) >= 6.0 for rz in risk_zs):
                risk_zs.append(pz)
            if len(risk_zs) >= 3:
                break
        risk_zs.sort()

        ratio = cfg.layer_height_mm / max(cfg.nozzle_diameter_mm, 0.1)
        mat = (cfg.filament_type or "PLA").upper()
        good_cooling = not any(k in mat for k in ("ABS", "ASA", "PC", "PA", "NYLON"))

        if good_cooling and ratio <= 0.45 and max_patch_mm2 <= 25.0 and flat_area <= 250.0 and stability_score >= 78.0 and island_count <= 6:
            level = "recommended"
            recommend = True
            label = "可尝试开启"
            reason = f"结构规整（平顶悬垂仅 {flat_area / 100.0:.1f} cm²、悬空岛 {island_count} 处且底面稳固），开启较安全"
        else:
            level = "not_recommended"
            recommend = False
            label = "建议关闭（防炒面）"
            reasons = []
            if island_count > 6:
                reasons.append(f"悬空/花边孤岛多达 {island_count} 处")
            if max_patch_mm2 > 25.0 or flat_area > 250.0:
                z_hint = ("（集中在 Z≈" + "/".join(f"{z:.0f}mm" for z in risk_zs) + "）") if risk_zs else ""
                reasons.append(f"存在平顶悬垂 {flat_area / 100.0:.1f} cm² / 最大块 {max_patch_mm2:.0f} mm²{z_hint}")
            if stability_score < 78.0:
                reasons.append("需保留完整树状支撑提供防晃与防卷边托底")
            if not good_cooling or ratio > 0.45:
                reasons.append(f"{cfg.layer_height_mm:.2f}mm 层高 / {mat} 自支撑裕度有限")
            reason = "，".join(reasons[:3]) + "；开启极易卷边或中途炒面"

        return {
            "flat_steep_area_mm2": flat_area,
            "max_flat_patch_mm2": max_patch_mm2,
            "recommend": recommend,
            "level": level,
            "label": label,
            "reason": reason,
            "risk_zs": risk_zs,
        }

    def _recommend_threshold_angle(
        self,
        nz: np.ndarray,
        cz: np.ndarray,
        areas: np.ndarray,
        island_count: int,
    ) -> tuple[int, str]:
        """Recommend an optimal OrcaSlicer support_threshold_angle (deg from horizontal)."""
        cfg = self.config
        ratio = cfg.layer_height_mm / max(cfg.nozzle_diameter_mm, 0.1)
        if ratio <= 0.35:
            base_deg = 25.0
        elif ratio <= 0.45:
            base_deg = 28.0
        elif ratio <= 0.55:
            base_deg = 30.0
        elif ratio <= 0.68:
            base_deg = 35.0
        else:
            base_deg = 38.0

        mat = (cfg.filament_type or "PLA").upper()
        mat_adj = 0.0
        if any(k in mat for k in ("ABS", "ASA")):
            mat_adj = 5.0
        elif any(k in mat for k in ("PETG", "TPU", "PA", "PC", "NYLON")):
            mat_adj = 4.0

        # Analyze downward slope angle distribution (0 deg = flat ceiling, 90 deg = vertical wall)
        down_mask = (nz < -0.05) & (cz > cfg.first_layer_mm + 0.15)
        slope_deg = np.degrees(np.arccos(np.clip(-nz[down_mask], 0.0, 1.0)))
        down_areas = areas[down_mask]

        band_steep = float(np.sum(down_areas[slope_deg < 25.0]))
        band_mid = float(np.sum(down_areas[(slope_deg >= 25.0) & (slope_deg < 35.0)]))
        band_gentle = float(np.sum(down_areas[(slope_deg >= 35.0) & (slope_deg < 60.0)]))

        deg = base_deg + mat_adj
        # Strategy & geometry adjustment
        if cfg.strategy == "min_support":
            deg -= 2.0
        elif cfg.strategy in ("balanced", "min_scar"):
            # If many fragile islands or steep overhangs exist near base_deg, keep a small safety margin
            if island_count >= 20 or band_steep > 2500.0:
                deg += 2.0

        # Snap to practical integer in [25, 45] (favor clean 25/28/30/32/35/40)
        deg = max(25.0, min(45.0, deg))
        snaps = [25, 28, 30, 32, 35, 38, 40, 45]
        rec = min(snaps, key=lambda s: abs(s - deg))

        reason_parts = [f"{cfg.layer_height_mm:.2f}mm 层高 / {mat}"]
        if band_gentle > max(band_steep + band_mid, 100.0) * 1.2:
            reason_parts.append(f"可放行约 {band_gentle / 100.0:.0f} cm² 自支撑缓坡")
        elif band_steep > 1500.0:
            reason_parts.append("保留陡峭悬垂与孤立尖点可靠支撑")
        else:
            reason_parts.append("兼顾成型成功率与省料")
        return rec, " · ".join(reason_parts)

    @staticmethod
    def _count_islands(mask: np.ndarray) -> int:
        ny, nx = mask.shape
        visited = np.zeros((ny, nx), dtype=bool)
        ys, xs = np.nonzero(mask)
        count = 0
        for y0, x0 in zip(ys.tolist(), xs.tolist()):
            if visited[y0, x0]:
                continue
            # Ignore 1-pixel noise specks unless they are genuine regions; count >= 2 cells
            stack = [(y0, x0)]
            visited[y0, x0] = True
            size = 0
            while stack:
                cy, cx = stack.pop()
                size += 1
                for dy in (-1, 0, 1):
                    ny_i = cy + dy
                    if ny_i < 0 or ny_i >= ny:
                        continue
                    for dx in (-1, 0, 1):
                        nx_i = cx + dx
                        if 0 <= nx_i < nx and mask[ny_i, nx_i] and not visited[ny_i, nx_i]:
                            visited[ny_i, nx_i] = True
                            stack.append((ny_i, nx_i))
            if size >= 2:
                count += 1
        return count

    @staticmethod
    def _build_heatmap_thumbnail(
        footprint: np.ndarray,
        vol_grid: np.ndarray,
        shadow_grid: np.ndarray,
        nx: int,
        ny: int,
        thumb: int = 24,
    ) -> dict[str, Any]:
        # Downsample into thumb x thumb integer codes:
        # 0=empty, 1=model safe, 2=mild overhang, 3=heavy overhang, 4=self-shadow overhang
        out = [[0] * thumb for _ in range(thumb)]
        max_v = float(np.max(vol_grid)) if vol_grid.size else 0.0
        for ty in range(thumb):
            y0 = int(ty * ny / thumb)
            y1 = max(y0 + 1, int((ty + 1) * ny / thumb))
            for tx in range(thumb):
                x0 = int(tx * nx / thumb)
                x1 = max(x0 + 1, int((tx + 1) * nx / thumb))
                sub_fp = footprint[y0:y1, x0:x1]
                if not np.any(sub_fp):
                    continue
                sub_sh = shadow_grid[y0:y1, x0:x1]
                sub_v = float(np.max(vol_grid[y0:y1, x0:x1]))
                if np.any(sub_sh) and sub_v > max_v * 0.08:
                    out[thumb - 1 - ty][tx] = 4
                elif max_v > 1e-6 and sub_v > max_v * 0.35:
                    out[thumb - 1 - ty][tx] = 3
                elif sub_v > 0.0:
                    out[thumb - 1 - ty][tx] = 2
                else:
                    out[thumb - 1 - ty][tx] = 1
        return {"w": thumb, "h": thumb, "cells": out}

    def _stage2_score(self, c: OrientationCandidate, base: OrientationCandidate) -> float:
        cfg = self.config
        v_norm = c.support_volume_mm3 / max(base.support_volume_mm3, 500.0)
        a_norm = c.overhang_area_mm2 / max(base.overhang_area_mm2, 50.0)
        s_norm = c.self_shadow_area_mm2 / max(base.overhang_area_mm2, 50.0)
        e_norm = c.exterior_ovh_area_mm2 / max(base.exterior_ovh_area_mm2, 50.0)
        h_norm = c.height_mm / max(base.height_mm, 20.0)
        isl_norm = c.island_count / max(float(base.island_count), 6.0)
        stab_pen = (100.0 - c.stability_score) / 100.0  # 0=perfect, 1=terrible
        fit_pen = 0.0 if c.fits_bed else 50.0

        # Extra risk penalty when CoM is outside the base hull
        com_pen = 0.0 if c.com_margin_mm >= 0.0 else min(1.5, abs(c.com_margin_mm) / 25.0)
        shadow_weight = 0.24 if cfg.build_plate_only else 0.14

        if cfg.critical_regions_mode:
            flat_norm = c.flat_steep_area_mm2 / max(base.flat_steep_area_mm2, 100.0)
            patch_pen = min(2.0, c.max_flat_patch_mm2 / 120.0)
            return (
                0.34 * flat_norm
                + 0.28 * patch_pen
                + 0.22 * v_norm
                + 0.16 * isl_norm
                + 0.10 * e_norm
                + 0.48 * stab_pen
                + 0.45 * com_pen
                + fit_pen
            )

        if cfg.strategy == "min_support":
            return (
                0.56 * v_norm
                + 0.20 * a_norm
                + shadow_weight * 0.6 * s_norm
                + 0.08 * isl_norm
                + 0.20 * stab_pen
                + 0.25 * com_pen
                + fit_pen
            )
        if cfg.strategy == "min_scar":
            return (
                0.18 * v_norm
                + 0.16 * a_norm
                + 0.44 * e_norm
                + 0.26 * s_norm
                + 0.10 * isl_norm
                + 0.26 * stab_pen
                + 0.25 * com_pen
                + fit_pen
            )
        if cfg.strategy == "fast_print":
            return (
                0.40 * v_norm
                + 0.14 * a_norm
                + 0.36 * h_norm
                + 0.08 * isl_norm
                + 0.25 * stab_pen
                + 0.25 * com_pen
                + fit_pen
            )
        # Default: 'balanced' (strict anti-spaghetti stability first, then cut supports)
        base_hull_pen = 0.0
        if c.height_mm > 70.0 and c.base_hull_area_mm2 < 2500.0:
            base_hull_pen = (2500.0 - c.base_hull_area_mm2) / 2500.0 * 0.45
        return (
            0.34 * v_norm
            + 0.14 * a_norm
            + shadow_weight * s_norm
            + 0.10 * e_norm
            + 0.08 * h_norm
            + 0.12 * isl_norm
            + 0.58 * stab_pen
            + 0.55 * com_pen
            + base_hull_pen
            + fit_pen
        )

    def run(
        self,
        progress_cb: Callable[[int, str], None] | None = None,
        cancel_event: threading.Event | None = None,
    ) -> tuple[OrientationCandidate, list[OrientationCandidate]]:
        def emit(pct: int, msg: str):
            if progress_cb is not None:
                progress_cb(pct, msg)

        def check_cancel():
            if cancel_event is not None and cancel_event.is_set():
                raise InterruptedError("计算已取消")

        cfg = self.config
        n_fib = {"fast": 160, "standard": 320, "fine": 520}.get(cfg.precision, 320)
        n_peaks = {"fast": 6, "standard": 9, "fine": 12}.get(cfg.precision, 9)

        emit(8, "阶段 1/3：生成全向球面候选方向...")
        axes = np.array(
            [[1, 0, 0], [-1, 0, 0], [0, 1, 0], [0, -1, 0], [0, 0, 1], [0, 0, -1]],
            dtype=np.float64,
        )
        pca_both = np.vstack([self.prep.pca_axes, -self.prep.pca_axes])
        raw_dirs = [self.u_cur[None, :], axes, pca_both, fibonacci_sphere(n_fib)]
        if len(self.prep.dominant_normals) > 0:
            raw_dirs.append(self.prep.dominant_normals)
        dirs = deduplicate_directions(np.vstack(raw_dirs), min_angle_deg=1.5)

        # Evaluate Stage 1 in chunks
        all_metrics: list[dict[str, float]] = []
        chunk = 64
        for i in range(0, len(dirs), chunk):
            check_cancel()
            batch = dirs[i : i + chunk]
            all_metrics.extend(self._stage1_eval_batch(batch))
            pct = 10 + int(38 * min(len(dirs), i + chunk) / max(len(dirs), 1))
            emit(pct, f"阶段 1/3：全向球面粗搜 ({min(len(dirs), i + chunk)}/{len(dirs)})...")

        base_m = all_metrics[0]
        ref_vol = max(base_m["sup_vol"], float(np.median([m["sup_vol"] for m in all_metrics])), 100.0)
        ref_area = max(base_m["sev_area"], float(np.median([m["sev_area"] for m in all_metrics])), 10.0)
        ref_h = max(base_m["height"], 10.0)

        scores = np.array([self._stage1_score(m, ref_vol, ref_area, ref_h) for m in all_metrics], dtype=np.float64)
        order = np.argsort(scores)

        # Pick diverse local peaks (pairwise separation >= 15 deg)
        peaks: list[np.ndarray] = []
        sep_cos = math.cos(math.radians(15.0))
        for idx in order:
            u = dirs[idx]
            if not peaks or float(np.max(np.dot(np.asarray(peaks), u))) < sep_cos:
                peaks.append(u)
            if len(peaks) >= n_peaks:
                break

        # Stage 2a: Multi-scale tangent-plane refinement around each peak
        emit(52, f"阶段 2/3：对 Top {len(peaks)} 方向进行 1° 级局部精搜...")
        refined_peaks: list[np.ndarray] = []
        for pi, u0 in enumerate(peaks):
            check_cancel()
            u_best = u0
            for radius_deg in (5.0, 2.2, 1.0):
                t1, t2 = tangent_basis(u_best)
                rad = math.radians(radius_deg)
                local_dirs = [u_best]
                for k in range(8):
                    ang = 2.0 * math.pi * k / 8.0
                    cand = _normalize(u_best + math.tan(rad) * (math.cos(ang) * t1 + math.sin(ang) * t2))
                    local_dirs.append(cand)
                local_arr = np.asarray(local_dirs, dtype=np.float64)
                lm = self._stage1_eval_batch(local_arr)
                ls = [self._stage1_score(m, ref_vol, ref_area, ref_h) for m in lm]
                u_best = local_arr[int(np.argmin(ls))]
            refined_peaks.append(u_best)
            emit(52 + int(18 * (pi + 1) / max(len(peaks), 1)), f"阶段 2/3：局部精搜 ({pi + 1}/{len(peaks)})...")

        # Deduplicate refined peaks (keep diversity >= 10 deg)
        refined_unique = deduplicate_directions(np.asarray(refined_peaks, dtype=np.float64), min_angle_deg=10.0)

        # Stage 2b: High-resolution Z-buffer physics on baseline + refined candidates
        emit(72, "阶段 3/3：高精度 Z-buffer 自遮挡与稳健度精算...")
        baseline = self._stage2_detailed_eval(self.u_cur, is_current=True, rank=0, label="当前姿态")
        baseline.score = self._stage2_score(baseline, baseline)

        detailed: list[OrientationCandidate] = []
        for idx, u in enumerate(refined_unique):
            check_cancel()
            # Skip candidates essentially identical to current (< 2 deg) to avoid duplicate card
            if float(np.dot(u, self.u_cur)) > math.cos(math.radians(2.0)):
                continue
            cand = self._stage2_detailed_eval(u, is_current=False)
            cand.score = self._stage2_score(cand, baseline)
            detailed.append(cand)
            emit(72 + int(26 * (idx + 1) / max(len(refined_unique), 1)), f"阶段 3/3：精算候选姿态 ({idx + 1}/{len(refined_unique)})...")

        detailed.sort(key=lambda c: c.score)
        top_list = detailed[: cfg.top_k]

        # Generate clear human-friendly pose labels
        for i, cand in enumerate(top_list):
            cand.rank = i + 1
            cand.label = self._describe_pose(cand, baseline)

        emit(100, "计算完成")
        return baseline, top_list

    def _describe_pose(self, cand: OrientationCandidate, base: OrientationCandidate) -> str:
        tags: list[str] = []
        if cand.rank == 1:
            tags.append("综合最优")
        elif cand.support_volume_mm3 < base.support_volume_mm3 * 0.5:
            tags.append("大幅减支撑")
        if cand.stability_score >= 82.0:
            tags.append("稳健")
        elif cand.brim_suggested:
            tags.append("建议 Brim")
        if cand.height_mm < base.height_mm * 0.85:
            tags.append("更矮省时")
        if cand.self_shadow_area_mm2 < base.self_shadow_area_mm2 * 0.5 and base.self_shadow_area_mm2 > 20.0:
            tags.append("少落模")
        if not tags:
            tags.append(f"候选 #{cand.rank}")
        return " · ".join(tags[:2])


# ---------------------------------------------------------------------------
# 3MF standalone loader / writer (for CLI validation and optional 3MF export)
# ---------------------------------------------------------------------------


def _parse_3mf_transform(text: str | None) -> np.ndarray:
    """Parse 3MF 12-number row-vector affine matrix into standard 4x4 column-vector matrix."""
    M = np.eye(4, dtype=np.float64)
    if not text:
        return M
    vals = [float(x) for x in text.strip().split()]
    if len(vals) != 12:
        return M
    # 3MF spec: [x y z 1] * [[m00 m01 m02 0], [m10 m11 m12 0], [m20 m21 m22 0], [m30 m31 m32 1]]
    M[0, :3] = [vals[0], vals[3], vals[6]]
    M[1, :3] = [vals[1], vals[4], vals[7]]
    M[2, :3] = [vals[2], vals[5], vals[8]]
    M[:3, 3] = [vals[9], vals[10], vals[11]]
    return M


def _format_3mf_transform(M: np.ndarray) -> str:
    vals = [
        M[0, 0], M[1, 0], M[2, 0],
        M[0, 1], M[1, 1], M[2, 1],
        M[0, 2], M[1, 2], M[2, 2],
        M[0, 3], M[1, 3], M[2, 3],
    ]
    return " ".join(f"{v:.9g}" for v in vals)


def load_3mf_first_object(path: str) -> tuple[np.ndarray, np.ndarray, tuple[float, float, float], dict[str, Any]]:
    """Load the first printable object's mesh and current rotation from a .3mf archive."""
    with zipfile.ZipFile(path, "r") as zf:
        root_xml = ET.fromstring(zf.read("3D/3dmodel.model"))
        ns_core = "http://schemas.microsoft.com/3dmanufacturing/core/2015/02"
        ns_prod = "http://schemas.microsoft.com/3dmanufacturing/production/2015/06"

        build_item = root_xml.find(f".//{{{ns_core}}}build/{{{ns_core}}}item")
        if build_item is None:
            raise ValueError("3MF 中未找到 build item")
        item_obj_id = build_item.attrib["objectid"]
        M_item = _parse_3mf_transform(build_item.attrib.get("transform"))

        # Decompose M_item into rotation + scale
        R_lin = M_item[:3, :3]
        sx = float(np.linalg.norm(R_lin[:, 0])) or 1.0
        sy = float(np.linalg.norm(R_lin[:, 1])) or 1.0
        sz = float(np.linalg.norm(R_lin[:, 2])) or 1.0
        R_cur = np.column_stack([R_lin[:, 0] / sx, R_lin[:, 1] / sy, R_lin[:, 2] / sz])
        if np.linalg.det(R_cur) < 0:
            sz = -sz
            R_cur[:, 2] *= -1.0
        cur_euler = matrix_to_euler_xyz(R_cur)

        # Find object definition and resolve components
        all_verts: list[np.ndarray] = []
        all_tris: list[np.ndarray] = []
        v_offset = 0

        def read_mesh_from_xml(xml_root: ET.Element, target_id: str, M_comp: np.ndarray):
            nonlocal v_offset
            for obj in xml_root.findall(f".//{{{ns_core}}}resources/{{{ns_core}}}object"):
                if obj.attrib.get("id") != target_id:
                    continue
                mesh_el = obj.find(f"{{{ns_core}}}mesh")
                if mesh_el is not None:
                    verts_el = mesh_el.find(f"{{{ns_core}}}vertices")
                    tris_el = mesh_el.find(f"{{{ns_core}}}triangles")
                    if verts_el is not None and tris_el is not None:
                        vs = np.array(
                            [[float(v.attrib["x"]), float(v.attrib["y"]), float(v.attrib["z"])] for v in verts_el],
                            dtype=np.float64,
                        )
                        ts = np.array(
                            [[int(t.attrib["v1"]), int(t.attrib["v2"]), int(t.attrib["v3"])] for t in tris_el],
                            dtype=np.int32,
                        )
                        vs = (vs @ M_comp[:3, :3].T) + M_comp[:3, 3][None, :]
                        # Apply instance scale before rotation
                        vs = vs * np.array([sx, sy, sz], dtype=np.float64)[None, :]
                        if sx * sy * sz < 0:
                            ts = ts[:, [0, 2, 1]]
                        all_verts.append(vs.astype(np.float32))
                        all_tris.append(ts + v_offset)
                        v_offset += len(vs)
                comps = obj.find(f"{{{ns_core}}}components")
                if comps is not None:
                    for comp in comps.findall(f"{{{ns_core}}}component"):
                        c_path = comp.attrib.get(f"{{{ns_prod}}}path")
                        c_id = comp.attrib["objectid"]
                        M_sub = M_comp @ _parse_3mf_transform(comp.attrib.get("transform"))
                        if c_path:
                            sub_name = c_path.lstrip("/")
                            sub_xml = ET.fromstring(zf.read(sub_name))
                            read_mesh_from_xml(sub_xml, c_id, M_sub)
                        else:
                            read_mesh_from_xml(xml_root, c_id, M_sub)

        read_mesh_from_xml(root_xml, item_obj_id, np.eye(4, dtype=np.float64))

        meta: dict[str, Any] = {"name": os.path.basename(path)}
        if "Metadata/project_settings.config" in zf.namelist():
            try:
                ps = json.loads(zf.read("Metadata/project_settings.config").decode("utf-8"))
                meta["support_on_build_plate_only"] = str(ps.get("support_on_build_plate_only", "0")) == "1"
                meta["printable_height"] = float(ps.get("printable_height", 270.0))
                meta["global_overhang_angle"] = float(ps.get("support_threshold_angle", 30.0))
                meta["layer_height"] = float(ps.get("layer_height", 0.20))
                nz_val = ps.get("nozzle_diameter", [0.40])
                meta["nozzle_diameter"] = float(nz_val[0] if isinstance(nz_val, list) and nz_val else nz_val)
                ft_val = ps.get("filament_type", ["PLA"])
                meta["filament_type"] = str(ft_val[0] if isinstance(ft_val, list) and ft_val else ft_val)
            except Exception:
                pass
        if "Metadata/model_settings.config" in zf.namelist():
            try:
                ms = ET.fromstring(zf.read("Metadata/model_settings.config"))
                for md in ms.findall(".//object/metadata"):
                    if md.attrib.get("key") == "support_threshold_angle":
                        meta["object_overhang_angle"] = float(md.attrib["value"])
                    elif md.attrib.get("key") == "name":
                        meta["name"] = md.attrib["value"]
            except Exception:
                pass

    if not all_verts:
        raise ValueError("未在 3MF 中找到网格几何体")
    return np.vstack(all_verts), np.vstack(all_tris), cur_euler, meta


def write_oriented_3mf(src_path: str, dst_path: str, euler_rad: tuple[float, float, float], verts_scaled: np.ndarray):
    """Write a copy of src_path with the first build item rotated and dropped onto Z=0."""
    R = euler_xyz_to_matrix(*euler_rad)
    V_rot = verts_scaled.astype(np.float64) @ R.T
    min_z = float(np.min(V_rot[:, 2]))

    with zipfile.ZipFile(src_path, "r") as zin:
        model_bytes = zin.read("3D/3dmodel.model")
        ET.register_namespace("", "http://schemas.microsoft.com/3dmanufacturing/core/2015/02")
        ET.register_namespace("p", "http://schemas.microsoft.com/3dmanufacturing/production/2015/06")
        root = ET.fromstring(model_bytes)
        ns_core = "http://schemas.microsoft.com/3dmanufacturing/core/2015/02"
        item = root.find(f".//{{{ns_core}}}build/{{{ns_core}}}item")
        if item is not None:
            M_old = _parse_3mf_transform(item.attrib.get("transform"))
            # Keep original XY center, drop min_z to 0
            M_new = np.eye(4, dtype=np.float64)
            M_new[:3, :3] = R
            M_new[0, 3] = M_old[0, 3]
            M_new[1, 3] = M_old[1, 3]
            M_new[2, 3] = -min_z
            item.attrib["transform"] = _format_3mf_transform(M_new)
        new_model_bytes = ET.tostring(root, encoding="utf-8", xml_declaration=True)

        with zipfile.ZipFile(dst_path, "w", compression=zipfile.ZIP_DEFLATED) as zout:
            for info in zin.infolist():
                if info.filename == "3D/3dmodel.model":
                    zout.writestr(info, new_model_bytes)
                else:
                    zout.writestr(info, zin.read(info.filename))


# ---------------------------------------------------------------------------
# Snapmaker Orca Host Scene Integration (UI-thread safe helpers)
# ---------------------------------------------------------------------------


def _panel():
    with _PANEL_LOCK:
        return _PANEL


def _post(payload: dict[str, Any]):
    panel = _panel()
    if panel is None:
        return
    try:
        if panel.is_open():
            panel.post(payload)
    except Exception:
        pass


def _parse_bed_size(bundle) -> tuple[float, float, float]:
    bed_x, bed_y, max_z = 250.0, 250.0, 270.0
    try:
        h_val = bundle.full_config_value("printable_height")
        if h_val is not None:
            max_z = float(str(h_val).strip())
    except Exception:
        pass
    try:
        area_val = bundle.full_config_value("printable_area")
        if area_val:
            xs, ys = [], []
            for token in str(area_val).replace(";", ",").split(","):
                token = token.strip()
                if "x" in token:
                    px, py = token.split("x", 1)
                    xs.append(float(px))
                    ys.append(float(py))
            if xs and ys:
                bed_x = max(xs) - min(xs)
                bed_y = max(ys) - min(ys)
    except Exception:
        pass
    return (max(bed_x, 50.0), max(bed_y, 50.0), max(max_z, 50.0))


def _read_process_params(bundle) -> tuple[float, float, str]:
    """Read active layer height, nozzle diameter, and filament type from preset bundle."""
    layer_h = 0.20
    nozzle_d = 0.40
    filament = "PLA"
    try:
        v = bundle.full_config_value("layer_height")
        if v is not None:
            layer_h = float(str(v).strip().split(",")[0].split(";")[0])
    except Exception:
        pass
    try:
        v = bundle.full_config_value("nozzle_diameter")
        if v is not None:
            nozzle_d = float(str(v).strip().split(",")[0].split(";")[0])
    except Exception:
        pass
    try:
        v = bundle.full_config_value("filament_type")
        if v is not None:
            tok = str(v).strip().split(";")[0].split(",")[0].strip().strip('"')
            if tok:
                filament = tok
    except Exception:
        pass
    return (max(0.04, min(1.0, layer_h)), max(0.15, min(2.0, nozzle_d)), filament)


def _read_scene_state() -> dict[str, Any]:
    """Read available objects and active preset hints on the UI thread."""
    model = orca.host.model()
    bundle = orca.host.preset_bundle()
    bed_x, bed_y, max_z = _parse_bed_size(bundle)
    layer_h, nozzle_d, filament = _read_process_params(bundle)

    build_plate_only = False
    try:
        bpo = bundle.full_config_value("support_on_build_plate_only")
        build_plate_only = str(bpo).strip() in ("1", "true", "True")
    except Exception:
        pass

    global_crit_only = False
    try:
        gco = bundle.full_config_value("support_critical_regions_only")
        global_crit_only = str(gco).strip() in ("1", "true", "True")
    except Exception:
        pass

    global_ovh = 30.0
    try:
        gv = bundle.full_config_value("support_threshold_angle")
        if gv is not None:
            global_ovh = float(str(gv).strip())
    except Exception:
        pass

    locked_id = None
    try:
        locked = orca.host.ui.locked_object()
        if isinstance(locked, dict) and locked.get("id"):
            locked_id = int(locked["id"])
    except Exception:
        pass

    objs = []
    for obj in model.objects():
        if obj.instance_count() == 0:
            continue
        inst = obj.instance(0)
        rot = inst.rotation()
        bbox = inst.bounding_box()
        obj_ovh = None
        obj_crit = None
        try:
            ov = obj.config_value("support_threshold_angle")
            if ov is not None:
                obj_ovh = float(str(ov).strip())
        except Exception:
            pass
        try:
            oc = obj.config_value("support_critical_regions_only")
            if oc is not None:
                obj_crit = str(oc).strip() in ("1", "true", "True")
        except Exception:
            pass
        objs.append(
            {
                "id": int(obj.id()),
                "name": str(obj.name or f"Object #{obj.id()}"),
                "facets": int(obj.facets_count()),
                "size_mm": [round(x, 1) for x in bbox.size] if bbox.defined else [0.0, 0.0, 0.0],
                "rotation_deg": [round(math.degrees(x), 1) for x in rot],
                "rotation_rad": [float(x) for x in rot],
                "object_overhang_angle": obj_ovh,
                "object_critical_only": obj_crit,
                "is_locked": (locked_id == int(obj.id())),
            }
        )

    return {
        "objects": objs,
        "bed_size_xy": [round(bed_x, 1), round(bed_y, 1)],
        "max_height_mm": round(max_z, 1),
        "build_plate_only": build_plate_only,
        "global_overhang_angle": global_ovh,
        "global_critical_only": global_crit_only,
        "layer_height": round(layer_h, 2),
        "nozzle_diameter": round(nozzle_d, 2),
        "filament_type": filament,
    }


def _snapshot_object_mesh(object_id: int) -> tuple[str, np.ndarray, np.ndarray, tuple[float, float, float]]:
    """Copy object's combined MODEL_PART mesh on UI thread so worker thread never touches C++ pointers."""
    model = orca.host.model()
    target = None
    for obj in model.objects():
        if int(obj.id()) == int(object_id):
            target = obj
            break
    if target is None:
        raise RuntimeError("所选对象已不在当前盘面上，请先刷新对象列表。")
    if target.instance_count() == 0:
        raise RuntimeError("所选对象没有可用实例。")

    inst = target.instance(0)
    cur_rot = tuple(float(x) for x in inst.rotation())
    scale = np.asarray(inst.scaling_factor(), dtype=np.float64)
    mirror = np.asarray(inst.mirror(), dtype=np.float64)
    sm = scale * mirror
    flip_winding = bool(sm[0] * sm[1] * sm[2] < 0.0)

    verts_list: list[np.ndarray] = []
    tris_list: list[np.ndarray] = []
    v_off = 0
    for vol in target.volumes():
        if not vol.is_model_part():
            continue
        mesh = vol.mesh()
        if mesh.is_empty():
            continue
        v_local = np.array(mesh.vertices(), dtype=np.float64, copy=True)
        t_local = np.array(mesh.triangles(), dtype=np.int32, copy=True)
        M_vol = np.array(vol.matrix(), dtype=np.float64, copy=True)
        # Apply volume-to-object matrix, then instance scale*mirror (matching Geometry::assemble_transform)
        v_obj = (v_local @ M_vol[:3, :3].T) + M_vol[:3, 3][None, :]
        vol_flip = bool(np.linalg.det(M_vol[:3, :3]) < 0.0)
        v_scaled = v_obj * sm[None, :]
        if vol_flip ^ flip_winding:
            t_local = t_local[:, [0, 2, 1]]
        verts_list.append(v_scaled.astype(np.float32))
        tris_list.append(t_local + v_off)
        v_off += len(v_scaled)

    if not verts_list:
        raise RuntimeError("所选对象不包含可打印的模型网格。")
    return str(target.name or f"Object #{object_id}"), np.vstack(verts_list), np.vstack(tris_list), cur_rot


def _measure_sliced_support(object_id: int) -> dict[str, Any] | None:
    """Read real sliced support volume, Layer-0 bed adhesion, and overhang curl risk on UI thread."""
    pr = orca.host.ui.current_print()
    if pr is None:
        return None
    for po in pr.objects():
        mo = po.model_object()
        if mo is None or int(mo.id()) != int(object_id):
            continue
        layers = po.layers()
        sup_layers = po.support_layers()
        if not layers:
            return None

        # 1. Exact Layer-0 real bed contact area (ExPolygon.area() is in scaled coord^2: 1e14 == 1 cm^2)
        first_layer_cm2 = 0.0
        try:
            for island in layers[0].lslices():
                first_layer_cm2 += float(island.area()) * 1e-14
        except Exception:
            pass

        # 2. Native overhang curl risk lines & auto-lift overhang area across all model layers
        curl_len_mm = 0.0
        curl_count = 0
        ovh_lift_cm2 = 0.0
        for lyr in layers:
            try:
                for cl in lyr.curl_lines(20000):
                    dx = (float(cl[2]) - float(cl[0])) * 1e-6
                    dy = (float(cl[3]) - float(cl[1])) * 1e-6
                    curl_len_mm += math.hypot(dx, dy)
                    curl_count += 1
            except Exception:
                pass
            try:
                for ov in lyr.overhangs_for_lift():
                    ovh_lift_cm2 += float(ov.area()) * 1e-14
            except Exception:
                pass

        # 3. Real sliced support extrusion volume
        sup_vol_mm3 = 0.0
        sup_path_count = 0
        for sl in sup_layers:
            paths = sl.support_paths()
            if paths is None:
                continue
            for p in paths.flatten_paths():
                pts = p.points()
                if len(pts) < 2:
                    continue
                diffs = np.diff(pts[:, :2].astype(np.float64), axis=0) * 1e-6
                seg_len = float(np.sum(np.linalg.norm(diffs, axis=1)))
                sup_vol_mm3 += seg_len * float(p.mm3_per_mm)
                sup_path_count += 1

        sup_cm3 = sup_vol_mm3 / 1000.0
        # Real-slice anti-spaghetti risk score (lower is safer & lighter)
        adhesion_pen = max(0.0, 2.5 - first_layer_cm2) * 18.0
        curl_pen = (curl_len_mm / 100.0) * 6.0
        real_score = sup_cm3 * 1.0 + adhesion_pen + curl_pen
        warnings = []
        if first_layer_cm2 < 1.5:
            warnings.append(f"首层真实接地仅 {first_layer_cm2:.2f} cm²，务必开启 8–10mm 外裙边（Brim）")
        if curl_len_mm > 80.0:
            warnings.append(f"检测到 {curl_len_mm:.0f} mm 悬垂翘边风险，请保持关闭「仅支撑关键区域」并满速冷却")

        return {
            "model_layers": len(layers),
            "support_layers": len(sup_layers),
            "support_cm3": round(sup_cm3, 2),
            "support_grams": round(sup_cm3 * 1.24, 2),
            "support_paths": sup_path_count,
            "first_layer_cm2": round(first_layer_cm2, 2),
            "curl_len_mm": round(curl_len_mm, 1),
            "curl_count": curl_count,
            "ovh_lift_cm2": round(ovh_lift_cm2, 2),
            "real_score": round(real_score, 2),
            "warnings": warnings,
        }
    return None


def _run_optimize_worker(
    object_id: int,
    object_name: str,
    verts: np.ndarray,
    tris: np.ndarray,
    cur_rot: tuple[float, float, float],
    cfg: OrientConfig,
):
    global _JOB_RUNNING
    t0 = time.perf_counter()
    try:
        _post({"cmd": "progress", "pct": 3, "text": f"预处理网格（{len(tris):,} 三角面）..."})
        prep = MeshPreprocess(verts, tris)
        opt = OrientationOptimizer(prep, cur_rot, cfg)

        def on_prog(pct: int, text: str):
            _post({"cmd": "progress", "pct": pct, "text": text})

        baseline, top_list = opt.run(progress_cb=on_prog, cancel_event=_JOB_CANCEL)
        elapsed = time.perf_counter() - t0

        _STATE["object_id"] = object_id
        _STATE["object_name"] = object_name
        _STATE["original_rotation"] = cur_rot
        _STATE["baseline"] = baseline
        _STATE["candidates"] = top_list

        _post(
            {
                "cmd": "results",
                "object_id": object_id,
                "object_name": object_name,
                "facets": prep.triangle_count,
                "elapsed_sec": round(elapsed, 2),
                "baseline": baseline.to_dict(baseline),
                "candidates": [c.to_dict(baseline) for c in top_list],
            }
        )
    except InterruptedError:
        _post({"cmd": "cancelled"})
    except Exception as exc:
        _post({"cmd": "error", "text": f"计算失败：{exc}\n{traceback.format_exc()[-400:]}"})
    finally:
        with _JOB_LOCK:
            _JOB_RUNNING = False


# ---------------------------------------------------------------------------
# Intelligent 1-Cut Plane Splitting Engine (Global Search + Exact Verification)
# ---------------------------------------------------------------------------


@dataclass
class CutConfig:
    overhang_angle_deg: float = 30.0
    precision: str = "standard"  # fast | standard | fine
    top_k: int = 5
    min_piece_area_frac: float = 0.14
    min_cut_area_mm2: float = 120.0


@dataclass
class CutCandidate:
    rank: int
    label: str
    normal_scaled: np.ndarray  # unit vector in v_scaled space
    offset_scaled: float  # plane dot(n, v_scaled) == d
    score: float
    total_support_mm3: float
    support_a_mm3: float
    support_b_mm3: float
    total_overhang_mm2: float
    total_flat_mm2: float
    cut_area_mm2: float
    perimeter_mm: float
    loops: int
    height_a_mm: float
    height_b_mm: float
    comp_a: int
    comp_b: int
    tiny_a: int
    tiny_b: int
    pin_radius_mm: float
    piece_a_pct: float = 50.0
    piece_b_pct: float = 50.0
    pin_sites: list[dict[str, Any]] = field(default_factory=list)
    preview_b64: str = ""

    def to_dict(self, base_sup_mm3: float, base_ovh_mm2: float, base_bed_mm2: float) -> dict[str, Any]:
        sup_pct = (
            (self.total_support_mm3 - base_sup_mm3) / max(base_sup_mm3, 1.0) * 100.0
            if base_sup_mm3 > 1e-6
            else 0.0
        )
        ovh_pct = (
            (self.total_overhang_mm2 - base_ovh_mm2) / max(base_ovh_mm2, 1.0) * 100.0
            if base_ovh_mm2 > 1e-6
            else 0.0
        )
        tiny_total = int(self.tiny_a + self.tiny_b)
        extra_parts = max(0, self.comp_a - 1) + max(0, self.comp_b - 1)
        if tiny_total == 0 and extra_parts <= 1 and self.cut_area_mm2 >= 500.0:
            quality_tag = "极佳切面"
            quality_cls = "ok"
        elif tiny_total == 0 and self.cut_area_mm2 >= 250.0:
            quality_tag = "稳健切面"
            quality_cls = "ok"
        elif tiny_total <= 1:
            quality_tag = "需留意碎件"
            quality_cls = "warn"
        else:
            quality_tag = "碎件较多"
            quality_cls = "bad"
        return {
            "rank": self.rank,
            "label": self.label,
            "normal_scaled": [round(float(x), 6) for x in self.normal_scaled],
            "offset_scaled": round(float(self.offset_scaled), 4),
            "support_cm3": round(self.total_support_mm3 / 1000.0, 2),
            "support_a_cm3": round(self.support_a_mm3 / 1000.0, 2),
            "support_b_cm3": round(self.support_b_mm3 / 1000.0, 2),
            "delta_support_pct": round(sup_pct, 1),
            "overhang_cm2": round(self.total_overhang_mm2 / 100.0, 2),
            "delta_overhang_pct": round(ovh_pct, 1),
            "flat_steep_cm2": round(self.total_flat_mm2 / 100.0, 2),
            "cut_area_cm2": round(self.cut_area_mm2 / 100.0, 2),
            "base_bed_cm2": round(base_bed_mm2 / 100.0, 2),
            "perimeter_mm": round(self.perimeter_mm, 1),
            "loops": int(self.loops),
            "height_a_mm": round(self.height_a_mm, 1),
            "height_b_mm": round(self.height_b_mm, 1),
            "comp_a": int(self.comp_a),
            "comp_b": int(self.comp_b),
            "tiny_total": tiny_total,
            "piece_a_pct": round(self.piece_a_pct, 0),
            "piece_b_pct": round(self.piece_b_pct, 0),
            "pin_radius_mm": round(self.pin_radius_mm, 1),
            "pin_sites": self.pin_sites,
            "quality_tag": quality_tag,
            "quality_cls": quality_cls,
            "preview_b64": self.preview_b64,
        }


def _hemisphere_directions(n_dirs: int) -> np.ndarray:
    """Nearly uniform unit normals on the upper hemisphere (since plane (n, d) == (-n, -d))."""
    full = fibonacci_sphere(max(16, n_dirs * 2))
    hemi = full[full[:, 2] >= 0.0]
    axes = np.array([[1.0, 0.0, 0.0], [0.0, 1.0, 0.0], [0.0, 0.0, 1.0]], dtype=np.float64)
    return deduplicate_directions(np.vstack([axes, hemi]), min_angle_deg=4.0)


def _slice_cross_section_stats(
    v0: np.ndarray,
    v1: np.ndarray,
    v2: np.ndarray,
    s0: np.ndarray,
    s1: np.ndarray,
    s2: np.ndarray,
    d: float,
    t1: np.ndarray,
    t2: np.ndarray,
) -> tuple[float, float, int, np.ndarray]:
    """Exact cross-section perimeter, Green's-theorem signed area, and loop count for plane s == d."""
    smin = np.minimum(np.minimum(s0, s1), s2)
    smax = np.maximum(np.maximum(s0, s1), s2)
    idx = np.flatnonzero((smin < d) & (smax > d))
    if len(idx) == 0:
        return 0.0, 0.0, 0, np.zeros((0, 2, 2), dtype=np.float64)

    a0, a1, a2 = v0[idx], v1[idx], v2[idx]
    d0, d1, d2 = s0[idx] - d, s1[idx] - d, s2[idx] - d

    p_a = np.zeros((len(idx), 3), dtype=np.float64)
    p_b = np.zeros((len(idx), 3), dtype=np.float64)

    c0 = ((d0 > 0) & (d1 <= 0) & (d2 <= 0)) | ((d0 <= 0) & (d1 > 0) & (d2 > 0))
    c1 = (~c0) & (((d1 > 0) & (d0 <= 0) & (d2 <= 0)) | ((d1 <= 0) & (d0 > 0) & (d2 > 0)))
    c2 = (~c0) & (~c1)

    def interp(va: np.ndarray, vb: np.ndarray, da: np.ndarray, db: np.ndarray) -> np.ndarray:
        denom = da - db
        t = da / np.where(np.abs(denom) > 1e-12, denom, 1e-12)
        return va + t[:, None] * (vb - va)

    if np.any(c0):
        pos = d0[c0] > 0
        e01 = interp(a0[c0], a1[c0], d0[c0], d1[c0])
        e02 = interp(a0[c0], a2[c0], d0[c0], d2[c0])
        p_a[c0] = np.where(pos[:, None], e01, e02)
        p_b[c0] = np.where(pos[:, None], e02, e01)
    if np.any(c1):
        pos = d1[c1] > 0
        e12 = interp(a1[c1], a2[c1], d1[c1], d2[c1])
        e10 = interp(a1[c1], a0[c1], d1[c1], d0[c1])
        p_a[c1] = np.where(pos[:, None], e12, e10)
        p_b[c1] = np.where(pos[:, None], e10, e12)
    if np.any(c2):
        pos = d2[c2] > 0
        e20 = interp(a2[c2], a0[c2], d2[c2], d0[c2])
        e21 = interp(a2[c2], a1[c2], d2[c2], d1[c2])
        p_a[c2] = np.where(pos[:, None], e20, e21)
        p_b[c2] = np.where(pos[:, None], e21, e20)

    ax = p_a @ t1
    ay = p_a @ t2
    bx = p_b @ t1
    by = p_b @ t2

    perimeter = float(np.sum(np.hypot(bx - ax, by - ay)))
    area = abs(0.5 * float(np.sum(ax * by - bx * ay)))
    segs_2d = np.stack([np.column_stack([ax, ay]), np.column_stack([bx, by])], axis=1)
    if len(segs_2d) < 3:
        return perimeter, area, 0, segs_2d

    all_x = np.concatenate([ax, bx])
    all_y = np.concatenate([ay, by])
    xmin, xmax = float(np.min(all_x)), float(np.max(all_x))
    ymin, ymax = float(np.min(all_y)), float(np.max(all_y))
    cell = max(1.5, max(xmax - xmin, ymax - ymin) / 80.0)
    nx = max(2, min(90, int(math.ceil((xmax - xmin) / cell)) + 2))
    ny = max(2, min(90, int(math.ceil((ymax - ymin) / cell)) + 2))
    grid = np.zeros((ny, nx), dtype=bool)
    mx = np.clip(((0.5 * (ax + bx) - xmin) / cell).astype(np.int32), 0, nx - 1)
    my = np.clip(((0.5 * (ay + by) - ymin) / cell).astype(np.int32), 0, ny - 1)
    grid[my, mx] = True

    visited = np.zeros_like(grid)
    ys, xs = np.nonzero(grid)
    loops = 0
    for y0, x0 in zip(ys.tolist(), xs.tolist()):
        if visited[y0, x0]:
            continue
        stack = [(y0, x0)]
        visited[y0, x0] = True
        cnt = 0
        while stack:
            cy, cx = stack.pop()
            cnt += 1
            for dy in (-1, 0, 1):
                yy = cy + dy
                if 0 <= yy < ny:
                    for dx in (-1, 0, 1):
                        xx = cx + dx
                        if 0 <= xx < nx and grid[yy, xx] and not visited[yy, xx]:
                            visited[yy, xx] = True
                            stack.append((yy, xx))
        if cnt >= 2:
            loops += 1
    return perimeter, area, loops, segs_2d


def _eval_cut_piece_fast(
    nz_s: np.ndarray,
    areas_s: np.ndarray,
    s_vals: np.ndarray,
    d: float,
    side_pos: bool,
    cos_thresh: float,
) -> tuple[float, float, float, float, float]:
    """Evaluate support volume, overhang area, flat<18 area, height, and surface area for one cut side."""
    if side_pos:
        mask = s_vals >= d
        if not np.any(mask):
            return 0.0, 0.0, 0.0, 0.0, 0.0
        h = s_vals[mask] - d
        nz = nz_s[mask]
    else:
        mask = s_vals <= d
        if not np.any(mask):
            return 0.0, 0.0, 0.0, 0.0, 0.0
        h = d - s_vals[mask]
        nz = -nz_s[mask]

    a = areas_s[mask]
    piece_area = float(np.sum(a))
    max_h = float(np.max(h))
    is_ovh = (nz < cos_thresh) & (h > 0.4)
    if not np.any(is_ovh):
        return 0.0, 0.0, 0.0, max_h, piece_area
    denom = max(1.0 + cos_thresh, 0.05)
    sev = np.clip((cos_thresh - nz[is_ovh]) / denom, 0.0, 1.0)
    proj = a[is_ovh] * np.maximum(0.0, -nz[is_ovh])
    sup_vol = float(np.sum(proj * h[is_ovh] * (0.55 + 0.45 * (sev ** 0.6))))
    ovh_area = float(np.sum(a[is_ovh]))
    cos_flat = -math.cos(math.radians(18.0))
    flat_area = float(np.sum(a[(nz < cos_flat) & (h > 0.4)]))
    return sup_vol, ovh_area, flat_area, max_h, piece_area


def _find_cut_pin_sites(
    segs_2d: np.ndarray,
    verts: np.ndarray,
    n: np.ndarray,
    d: float,
    t_u: np.ndarray,
    t_v: np.ndarray,
    max_pins: int = 2,
    grid_n: int = 64,
) -> tuple[float, list[dict[str, Any]]]:
    """Find up to max_pins well-separated interior Pole-of-Inaccessibility pin sites with wall & thickness safety."""
    if len(segs_2d) < 3:
        return 0.0, []
    ax, ay = segs_2d[:, 0, 0], segs_2d[:, 0, 1]
    bx, by = segs_2d[:, 1, 0], segs_2d[:, 1, 1]
    xmin, xmax = float(min(ax.min(), bx.min())), float(max(ax.max(), bx.max()))
    ymin, ymax = float(min(ay.min(), by.min())), float(max(ay.max(), by.max()))
    if xmax - xmin < 1e-3 or ymax - ymin < 1e-3:
        return 0.0, []
    xs = np.linspace(xmin, xmax, grid_n)
    ys = np.linspace(ymin, ymax, grid_n)
    gx, gy = np.meshgrid(xs, ys)
    pts_x = gx.ravel()
    pts_y = gy.ravel()

    inside = np.zeros(len(pts_x), dtype=bool)
    for i in range(len(ax)):
        y1, y2 = ay[i], by[i]
        cond = (y1 > pts_y) != (y2 > pts_y)
        if not np.any(cond):
            continue
        x_int = ax[i] + (pts_y[cond] - y1) * (bx[i] - ax[i]) / (y2 - y1 + 1e-12)
        inside[cond] ^= pts_x[cond] < x_int

    in_idx = np.flatnonzero(inside)
    if len(in_idx) == 0:
        return 0.0, []
    ix, iy = pts_x[in_idx], pts_y[in_idx]
    mx = 0.5 * (ax + bx)
    my = 0.5 * (ay + by)
    min_d2 = np.full(len(in_idx), np.inf, dtype=np.float64)
    for j in range(0, len(mx), 256):
        dx = ix[:, None] - mx[None, j : j + 256]
        dy = iy[:, None] - my[None, j : j + 256]
        min_d2 = np.minimum(min_d2, np.min(dx * dx + dy * dy, axis=1))
    radii = np.sqrt(min_d2)
    max_r = float(np.max(radii))

    # Project subsampled mesh vertices into (u, v, s) once to check normal thickness on +n and -n sides
    v_step = max(1, len(verts) // 32000)
    sv = verts[::v_step].astype(np.float64)
    vs_n = sv @ n - d
    vs_u = sv @ t_u
    vs_v = sv @ t_v

    avail = radii.copy()
    sites: list[dict[str, Any]] = []
    min_clearance = 4.2  # Leave >= 2.2mm wall around a >= 2.0mm radius pin
    for _ in range(max_pins * 3):
        if len(sites) >= max_pins:
            break
        bi = int(np.argmax(avail))
        r_clr = float(avail[bi])
        if r_clr < min_clearance:
            break
        pu, pv = float(ix[bi]), float(iy[bi])
        # Mask out neighborhood around this candidate so subsequent pins are well-separated
        sep_r = max(14.0, r_clr * 0.75)
        too_close = ((ix - pu) ** 2 + (iy - pv) ** 2) < (sep_r * sep_r)
        avail[too_close] = 0.0

        # Check local shell thickness on both +n and -n sides within probe radius
        probe_r = max(6.0, min(14.0, r_clr * 0.6))
        near = ((vs_u - pu) ** 2 + (vs_v - pv) ** 2) <= (probe_r * probe_r)
        near_pos = vs_n[near & (vs_n > 0.5)]
        near_neg = -vs_n[near & (vs_n < -0.5)]
        if len(near_pos) == 0 or len(near_neg) == 0:
            continue
        # Use 25th percentile to avoid being fooled by a distant tall feature while ignoring tiny cut-edge noise
        h_pos = float(np.percentile(near_pos, 35))
        h_neg = float(np.percentile(near_neg, 35))
        min_side_h = min(h_pos, h_neg)
        if min_side_h < 4.5:
            continue

        safe_r = round(min(3.5, max(2.0, r_clr - 2.2)), 1)
        safe_depth = round(min(5.0, max(2.2, min_side_h - 2.2)), 1)
        pos_3d = d * n + pu * t_u + pv * t_v
        sites.append(
            {
                "pos_scaled": [round(float(x), 4) for x in pos_3d],
                "clearance_r": round(r_clr, 1),
                "radius": safe_r,
                "depth": safe_depth,
            }
        )

    return max_r, sites


def _count_side_fragments(
    verts: np.ndarray,
    tris: np.ndarray,
    n: np.ndarray,
    d: float,
    side_pos: bool,
) -> tuple[int, int]:
    """Count connected 3D mesh components and tiny chip fragments (<1.5% verts) on one side of plane."""
    sv = verts @ n.astype(np.float32)
    keep_v = (sv >= d) if side_pos else (sv <= d)
    t_keep = keep_v[tris[:, 0]] & keep_v[tris[:, 1]] & keep_v[tris[:, 2]]
    sub_t = tris[t_keep]
    if len(sub_t) == 0:
        return 0, 0
    active_verts = np.unique(sub_t)
    total_active = len(active_verts)
    parent = np.arange(len(verts), dtype=np.int32)

    e0 = np.concatenate([sub_t[:, 0], sub_t[:, 1], sub_t[:, 2]])
    e1 = np.concatenate([sub_t[:, 1], sub_t[:, 2], sub_t[:, 0]])
    for _ in range(64):
        p0 = parent[e0]
        p1 = parent[e1]
        mn = np.minimum(p0, p1)
        changed = (p0 != mn) | (p1 != mn)
        if not np.any(changed):
            break
        np.minimum.at(parent, e0[changed], mn[changed])
        np.minimum.at(parent, e1[changed], mn[changed])
        parent = parent[parent]

    for _ in range(8):
        nxt = parent[parent]
        if np.array_equal(nxt, parent):
            break
        parent = nxt

    roots = parent[active_verts]
    _, counts = np.unique(roots, return_counts=True)
    tiny_thresh = max(80, int(total_active * 0.015))
    tiny = int(np.sum(counts < tiny_thresh))
    return int(len(counts)), tiny


def _encode_png_base64(rgb: np.ndarray) -> str:
    """Encode (H, W, 3) uint8 RGB array to a compact data:image/png;base64 string using stdlib only."""
    h, w, _ = rgb.shape
    raw = b"".join(b"\x00" + rgb[y].tobytes() for y in range(h))

    def chunk(tag: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b"")
    return "data:image/png;base64," + base64.b64encode(png).decode("ascii")


def _render_cut_thumbnail_b64(
    centroids: np.ndarray,
    normals: np.ndarray,
    R_cur: np.ndarray,
    plane_n: np.ndarray,
    plane_d: float,
    size: int = 104,
) -> str:
    """Render a crisp 3/4 shaded preview of Piece A (coral), Piece B (blue), and the cyan cut seam."""
    img = np.full((size, size, 3), 25, dtype=np.uint8)
    step = max(1, len(centroids) // 36000)
    rc = centroids[::step].astype(np.float32)
    rn = normals[::step].astype(np.float32)

    # Align with object's current plate upright orientation, then tilt to a 3/4 front view
    R_cam = (euler_xyz_to_matrix(math.radians(-68.0), 0.0, math.radians(28.0)) @ R_cur).astype(np.float32)
    P = rc @ R_cam.T
    N = rn @ R_cam.T

    xmin, xmax = float(np.min(P[:, 0])), float(np.max(P[:, 0]))
    ymin, ymax = float(np.min(P[:, 1])), float(np.max(P[:, 1]))
    span = max(xmax - xmin, ymax - ymin, 1.0)
    margin = 8.0
    scale = (size - 2.0 * margin) / span
    cx, cy = 0.5 * (xmin + xmax), 0.5 * (ymin + ymax)

    px = np.clip((size * 0.5 + (P[:, 0] - cx) * scale).astype(np.int32), 0, size - 2)
    py = np.clip((size * 0.5 - (P[:, 1] - cy) * scale).astype(np.int32), 0, size - 2)
    pz = P[:, 2]

    light = np.array([0.35, 0.45, 0.82], dtype=np.float32)
    light /= float(np.linalg.norm(light))
    lambert = np.clip(N @ light, 0.14, 1.0)

    s = rc @ plane_n.astype(np.float32)
    span_n = max(float(np.max(s) - np.min(s)), 10.0)
    band = max(1.4, span_n * 0.015)

    rgb = np.empty((len(rc), 3), dtype=np.float32)
    # Piece A (+n): warm coral
    rgb[:, 0] = 212.0 * lambert + 24.0
    rgb[:, 1] = 152.0 * lambert + 22.0
    rgb[:, 2] = 132.0 * lambert + 24.0
    # Piece B (-n): cool sky blue
    side_b = s < plane_d
    rgb[side_b, 0] = 120.0 * lambert[side_b] + 24.0
    rgb[side_b, 1] = 172.0 * lambert[side_b] + 26.0
    rgb[side_b, 2] = 230.0 * lambert[side_b] + 28.0
    # Glowing cyan cut plane seam
    on_cut = np.abs(s - plane_d) <= band
    rgb[on_cut] = [0.0, 245.0, 200.0]

    order = np.argsort(pz)
    px_s, py_s = px[order], py[order]
    col = np.clip(rgb[order], 0.0, 255.0).astype(np.uint8)
    img[py_s, px_s] = col
    img[py_s, px_s + 1] = col
    img[py_s + 1, px_s] = col
    img[py_s + 1, px_s + 1] = col
    return _encode_png_base64(img)


class AutoCutOptimizer:
    """Two-stage global 1-cut plane search: coarse hemisphere sweep + exact full-mesh verification."""

    def __init__(self, prep: MeshPreprocess, current_euler_rad: tuple[float, float, float], config: CutConfig):
        self.prep = prep
        self.current_euler_rad = current_euler_rad
        self.R_cur = euler_xyz_to_matrix(*current_euler_rad)
        self.u_cur = _normalize(self.R_cur.T @ np.array([0.0, 0.0, 1.0], dtype=np.float64))
        self.config = config

    def _classify_cut_label(self, n_scaled: np.ndarray) -> str:
        n_world = self.R_cur @ n_scaled
        abs_z = abs(float(n_world[2]))
        if abs_z >= 0.85:
            return "水平横切（上下分件）"
        if abs_z <= 0.32:
            return "纵切对开（贝壳平放）"
        return "斜切剖分（大平底着床）"

    def run(
        self,
        progress_cb: Callable[[int, str], None] | None = None,
        cancel_event: threading.Event | None = None,
    ) -> tuple[dict[str, float], list[CutCandidate]]:
        def emit(pct: int, msg: str):
            if progress_cb is not None:
                progress_cb(pct, msg)

        def check_cancel():
            if cancel_event is not None and cancel_event.is_set():
                raise InterruptedError("切件搜索已取消")

        cfg = self.config
        cos_thresh = -math.cos(math.radians(cfg.overhang_angle_deg))

        emit(8, "阶段 1/3：评估当前未切件基准支撑...")
        # Uncut baseline on full mesh in current orientation
        f_cent = self.prep.centroids.astype(np.float64)
        f_norm = self.prep.normals.astype(np.float64)
        f_area = self.prep.areas.astype(np.float64)
        z_cur = f_cent @ self.u_cur
        nz_cur = f_norm @ self.u_cur
        zmin_cur = float(np.min(z_cur))
        zmax_cur = float(np.max(z_cur))
        base_sup, base_ovh, base_flat, base_h, _ = _eval_cut_piece_fast(
            nz_cur, f_area, z_cur, zmin_cur, True, cos_thresh
        )
        base_bed = float(np.sum(f_area[(z_cur <= zmin_cur + 0.45) & (nz_cur < -0.5)]))
        baseline_info = {
            "support_mm3": base_sup,
            "support_cm3": round(base_sup / 1000.0, 2),
            "overhang_mm2": base_ovh,
            "overhang_cm2": round(base_ovh / 100.0, 2),
            "flat_mm2": base_flat,
            "bed_mm2": base_bed,
            "bed_cm2": round(base_bed / 100.0, 2),
            "height_mm": round(zmax_cur - zmin_cur, 1),
        }

        n_hemi = {"fast": 24, "standard": 42, "fine": 64}.get(cfg.precision, 42)
        n_offsets = {"fast": 13, "standard": 17, "fine": 21}.get(cfg.precision, 17)
        n_verify = {"fast": 14, "standard": 22, "fine": 30}.get(cfg.precision, 22)

        normals_cand = deduplicate_directions(
            np.vstack([self.prep.pca_axes, _hemisphere_directions(n_hemi)]),
            min_angle_deg=5.0,
        )

        # Coarse screening on stratified faces (~22k, area-scaled so totals match full mesh)
        # Note: Do NOT run Green's theorem cross-section on subsampled triangles (open contour gives wrong area/loops).
        # Screen purely by support volume, overhang area, flat<18 area, and balance; verify exact cross-section on full mesh!
        c_cent = self.prep.c_centroids.astype(np.float64)
        c_norm = self.prep.c_normals.astype(np.float64)
        c_area = self.prep.c_areas.astype(np.float64)
        total_area = max(float(np.sum(c_area)), 1.0)

        ref_sup = max(base_sup, 1000.0)
        ref_ovh = max(base_ovh, 100.0)
        ref_flat = max(base_flat, 100.0)

        coarse_cands: list[dict[str, Any]] = []
        for ni, n in enumerate(normals_cand):
            check_cancel()
            s_c = c_cent @ n
            nz_c = c_norm @ n
            smin, smax = float(np.min(s_c)), float(np.max(s_c))
            span = smax - smin
            if span < 15.0:
                continue

            for frac in np.linspace(0.18, 0.82, n_offsets):
                d = smin + float(frac) * span
                sup_a, ovh_a, flat_a, h_a, area_a = _eval_cut_piece_fast(nz_c, c_area, s_c, d, True, cos_thresh)
                sup_b, ovh_b, flat_b, h_b, area_b = _eval_cut_piece_fast(nz_c, c_area, s_c, d, False, cos_thresh)
                if min(area_a, area_b) / total_area < cfg.min_piece_area_frac:
                    continue

                tot_sup = sup_a + sup_b
                tot_ovh = ovh_a + ovh_b
                tot_flat = flat_a + flat_b
                h_term = (h_a + h_b) / max(base_h * 1.5, 40.0)
                score = (
                    0.54 * (tot_sup / ref_sup)
                    + 0.24 * (tot_ovh / ref_ovh)
                    + 0.16 * (tot_flat / ref_flat)
                    + 0.06 * h_term
                )
                coarse_cands.append({"score": score, "n": n, "d": d})

            if (ni + 1) % 6 == 0 or ni + 1 == len(normals_cand):
                pct = 12 + int(36 * (ni + 1) / max(len(normals_cand), 1))
                emit(pct, f"阶段 1/3：全局候选切面粗筛 ({ni + 1}/{len(normals_cand)} 法向)...")

        if not coarse_cands:
            return baseline_info, []

        coarse_cands.sort(key=lambda x: x["score"])
        diverse: list[dict[str, Any]] = []
        cos_dup = math.cos(math.radians(15.0))
        for c in coarse_cands:
            dup = False
            for k in diverse:
                dot = float(np.dot(c["n"], k["n"]))
                if abs(dot) > cos_dup and abs(c["d"] - (k["d"] if dot >= 0 else -k["d"])) < 12.0:
                    dup = True
                    break
            if not dup:
                diverse.append(c)
            if len(diverse) >= n_verify:
                break

        # Stage 2: Exact full-mesh verification + 3D fragment & tiny-chip check
        emit(55, f"阶段 2/3：对 Top {len(diverse)} 切面做全网格精确校验与防碎件检测...")
        fv0 = self.prep.vertices[self.prep.valid_triangles[:, 0]].astype(np.float64)
        fv1 = self.prep.vertices[self.prep.valid_triangles[:, 1]].astype(np.float64)
        fv2 = self.prep.vertices[self.prep.valid_triangles[:, 2]].astype(np.float64)

        verified: list[CutCandidate] = []
        for idx, c in enumerate(diverse):
            check_cancel()
            n, d = c["n"], float(c["d"])
            t_u, t_v = tangent_basis(n)
            s_c = f_cent @ n
            nz_c = f_norm @ n
            s0, s1, s2 = fv0 @ n, fv1 @ n, fv2 @ n
            sup_a, ovh_a, flat_a, h_a, area_a = _eval_cut_piece_fast(nz_c, f_area, s_c, d, True, cos_thresh)
            sup_b, ovh_b, flat_b, h_b, area_b = _eval_cut_piece_fast(nz_c, f_area, s_c, d, False, cos_thresh)
            perim, cut_area, loops, segs_2d = _slice_cross_section_stats(fv0, fv1, fv2, s0, s1, s2, d, t_u, t_v)
            if cut_area < cfg.min_cut_area_mm2 or loops == 0:
                continue

            pin_r, pin_sites = _find_cut_pin_sites(segs_2d, self.prep.vertices, n, d, t_u, t_v, max_pins=2, grid_n=64)
            comp_a, tiny_a = _count_side_fragments(self.prep.vertices, self.prep.valid_triangles, n, d, True)
            comp_b, tiny_b = _count_side_fragments(self.prep.vertices, self.prep.valid_triangles, n, d, False)

            tot_sup = sup_a + sup_b
            tot_ovh = ovh_a + ovh_b
            tot_flat = flat_a + flat_b
            tot_piece_area = max(area_a + area_b, 1.0)
            pct_a = area_a / tot_piece_area * 100.0
            pct_b = 100.0 - pct_a
            frag_pen = (max(0, comp_a - 1) + max(0, comp_b - 1)) * 0.35 + (tiny_a + tiny_b) * 0.60
            exact_score = (
                0.52 * (tot_sup / ref_sup)
                + 0.22 * (tot_ovh / ref_ovh)
                + 0.18 * (tot_flat / ref_flat)
                + frag_pen
                + max(0, loops - 2) * 0.12
                + (perim / 500.0) * 0.10
                + max(0.0, (500.0 - cut_area) / 500.0) * 0.40
                + (0.25 if pin_r < 3.0 else 0.0)
            )
            verified.append(
                CutCandidate(
                    rank=0,
                    label=self._classify_cut_label(n),
                    normal_scaled=n.copy(),
                    offset_scaled=d,
                    score=exact_score,
                    total_support_mm3=tot_sup,
                    support_a_mm3=sup_a,
                    support_b_mm3=sup_b,
                    total_overhang_mm2=tot_ovh,
                    total_flat_mm2=tot_flat,
                    cut_area_mm2=cut_area,
                    perimeter_mm=perim,
                    loops=loops,
                    height_a_mm=h_a,
                    height_b_mm=h_b,
                    comp_a=comp_a,
                    comp_b=comp_b,
                    tiny_a=tiny_a,
                    tiny_b=tiny_b,
                    pin_radius_mm=pin_r,
                    piece_a_pct=pct_a,
                    piece_b_pct=pct_b,
                    pin_sites=pin_sites,
                )
            )
            emit(55 + int(35 * (idx + 1) / max(len(diverse), 1)), f"阶段 2/3：精确校验 ({idx + 1}/{len(diverse)})...")

        verified.sort(key=lambda x: x.score)
        top = verified[: cfg.top_k]

        emit(92, "阶段 3/3：渲染 3D 切面预览图...")
        for rank, item in enumerate(top, 1):
            check_cancel()
            item.rank = rank
            item.preview_b64 = _render_cut_thumbnail_b64(
                self.prep.centroids, self.prep.normals, self.R_cur, item.normal_scaled, item.offset_scaled
            )

        emit(100, "智能切件方案生成完成")
        return baseline_info, top


def _run_cut_worker(
    object_id: int,
    object_name: str,
    verts: np.ndarray,
    tris: np.ndarray,
    cur_rot: tuple[float, float, float],
    cfg: CutConfig,
):
    global _JOB_RUNNING
    t0 = time.perf_counter()
    try:
        _post({"cmd": "progress", "pct": 3, "text": f"预处理网格（{len(tris):,} 三角面）..."})
        prep = MeshPreprocess(verts, tris)
        opt = AutoCutOptimizer(prep, cur_rot, cfg)

        def on_prog(pct: int, text: str):
            _post({"cmd": "progress", "pct": pct, "text": text})

        base_info, top_cuts = opt.run(progress_cb=on_prog, cancel_event=_JOB_CANCEL)
        elapsed = time.perf_counter() - t0

        _STATE["object_id"] = object_id
        _STATE["object_name"] = object_name
        _STATE["original_rotation"] = cur_rot
        _STATE["cut_baseline"] = base_info
        _STATE["cut_candidates"] = top_cuts

        _post(
            {
                "cmd": "cut_results",
                "object_id": object_id,
                "object_name": object_name,
                "facets": prep.triangle_count,
                "elapsed_sec": round(elapsed, 2),
                "baseline": base_info,
                "candidates": [
                    c.to_dict(base_info["support_mm3"], base_info["overhang_mm2"], base_info["bed_mm2"])
                    for c in top_cuts
                ],
            }
        )
    except InterruptedError:
        _post({"cmd": "cancelled"})
    except Exception as exc:
        _post({"cmd": "error", "text": f"切件分析失败：{exc}\n{traceback.format_exc()[-400:]}"})
    finally:
        with _JOB_LOCK:
            _JOB_RUNNING = False


def _run_post_cut_orient_worker(
    pieces: list[dict[str, Any]],
    post_cut_mode: str,
    connector_mode: str,
    auto_arrange: bool,
    cut_meta: dict[str, Any],
    base_cfg: OrientConfig,
):
    """Evaluate independent best orientation for each cut piece on worker thread; UI thread applies rotations."""
    global _JOB_RUNNING
    try:
        actions: list[dict[str, Any]] = []
        piece_notes: list[str] = []
        n_pieces = max(len(pieces), 1)
        for idx, p in enumerate(pieces):
            if _JOB_CANCEL.is_set():
                raise InterruptedError("逐块定向已取消")
            oid = int(p["object_id"])
            name = str(p["name"])
            verts = p["verts"]
            tris = p["tris"]
            cur_rot = p["cur_rot"]
            is_lower_b = bool(p.get("is_lower_b", False))

            _post(
                {
                    "cmd": "progress",
                    "pct": int(15 + 75 * idx / n_pieces),
                    "text": f"逐块优化姿态 ({idx + 1}/{n_pieces})：{name}...",
                }
            )
            prep = MeshPreprocess(verts, tris)
            opt = OrientationOptimizer(prep, cur_rot, base_cfg)
            baseline, top_list = opt.run(cancel_event=_JOB_CANCEL)
            best = top_list[0] if top_list else None

            base_sup = baseline.support_volume_mm3
            should_rotate = False
            reason = f"保留切面平放（预计支撑 {base_sup / 1000.0:.2f} cm³，稳健 {baseline.stability_score:.0f}）"

            if best is not None:
                best_sup = best.support_volume_mm3
                saved_mm3 = base_sup - best_sup
                saved_pct = (saved_mm3 / max(base_sup, 1.0)) * 100.0
                if post_cut_mode == "auto_orient":
                    if best.score < baseline.score:
                        should_rotate = True
                        reason = (
                            f"独立最佳角度（支撑 {base_sup / 1000.0:.1f}→{best_sup / 1000.0:.1f} cm³，"
                            f"稳健 {best.stability_score:.0f}）"
                        )
                else:
                    # 'smart' hybrid: keep flat-on-cut unless rotating saves >=25% & >=8cm3 with good stability,
                    # OR piece B carries a protruding Plug peg on its bottom cut face.
                    if connector_mode == "plug" and is_lower_b and cut_meta.get("connector_count", 0) > 0:
                        should_rotate = True
                        reason = f"B件带凸榫已自动改旋最佳姿态（预计支撑 {best_sup / 1000.0:.2f} cm³）"
                    elif saved_pct >= 25.0 and saved_mm3 >= 8000.0 and best.stability_score >= 65.0:
                        should_rotate = True
                        reason = (
                            f"智能改旋最佳姿态（支撑再降 {saved_pct:.0f}%：{base_sup / 1000.0:.1f}→"
                            f"{best_sup / 1000.0:.1f} cm³，稳健 {best.stability_score:.0f}）"
                        )

            if should_rotate and best is not None:
                actions.append(
                    {
                        "object_id": oid,
                        "name": name,
                        "euler_rad": [float(x) for x in best.euler_rad],
                    }
                )
            piece_notes.append(f"{name}：{reason}")

        _post(
            {
                "cmd": "post_cut_orient_ready",
                "actions": actions,
                "piece_notes": piece_notes,
                "auto_arrange": auto_arrange,
                "cut_meta": cut_meta,
            }
        )
    except InterruptedError:
        _post({"cmd": "cancelled"})
    except Exception as exc:
        _post({"cmd": "error", "text": f"切后逐块定向失败：{exc}"})
    finally:
        with _JOB_LOCK:
            _JOB_RUNNING = False


# ---------------------------------------------------------------------------
# Embedded Dock Panel HTML / CSS / JS (Dark theme tailored for Snapmaker Orca)
# ---------------------------------------------------------------------------

HTML = r"""<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8" />
<style>
  :root {
    --bg: #1e1f22;
    --panel: #27292e;
    --card: #2f3238;
    --card-hover: #363a42;
    --border: #3c4048;
    --text: #eceef2;
    --muted: #9aa0ab;
    --accent: #00b894;
    --accent-dim: rgba(0, 184, 148, 0.16);
    --warn: #f39c12;
    --warn-dim: rgba(243, 156, 18, 0.16);
    --danger: #e74c3c;
    --danger-dim: rgba(231, 76, 60, 0.18);
    --info: #4ea8de;
  }
  * { box-sizing: border-box; }
  html, body { height: 100%; margin: 0; }
  body {
    display: flex; flex-direction: column;
    font: 12.5px/1.45 "Segoe UI", "Microsoft YaHei", sans-serif;
    color: var(--text); background: var(--bg);
    overflow: hidden;
  }
  header {
    padding: 12px 14px 10px;
    background: var(--panel);
    border-bottom: 1px solid var(--border);
  }
  .title-row { display: flex; align-items: center; justify-content: space-between; gap: 8px; }
  h1 { margin: 0; font-size: 14.5px; font-weight: 600; letter-spacing: .2px; }
  .badge {
    font-size: 11px; padding: 2px 7px; border-radius: 999px;
    background: var(--accent-dim); color: var(--accent); font-weight: 600;
  }
  .sub { margin: 3px 0 0; font-size: 11.5px; color: var(--muted); }
  #scroll { flex: 1; overflow-y: auto; padding: 12px 14px 18px; }
  .section {
    background: var(--panel);
    border: 1px solid var(--border);
    border-radius: 10px;
    padding: 10px 12px;
    margin-bottom: 10px;
  }
  .sec-title {
    font-size: 11.5px; font-weight: 600; color: var(--muted);
    margin: 0 0 8px; display: flex; align-items: center; justify-content: space-between;
  }
  .row { display: flex; align-items: center; gap: 8px; margin-bottom: 8px; }
  .row:last-child { margin-bottom: 0; }
  select, input[type="number"] {
    background: var(--card); color: var(--text);
    border: 1px solid var(--border); border-radius: 7px;
    padding: 5px 8px; font: inherit; outline: none;
  }
  select { flex: 1; min-width: 0; }
  input[type="range"] { flex: 1; accent-color: var(--accent); cursor: pointer; }
  input[type="number"] { width: 58px; text-align: center; }
  button {
    font: inherit; border: 1px solid var(--border); border-radius: 8px;
    background: var(--card); color: var(--text);
    padding: 6px 10px; cursor: pointer; transition: background .15s, border-color .15s;
  }
  button:hover:not(:disabled) { background: var(--card-hover); border-color: #555b66; }
  button:disabled { opacity: .45; cursor: default; }
  button.primary {
    background: var(--accent); border-color: var(--accent); color: #0b1f1a; font-weight: 600;
  }
  button.primary:hover:not(:disabled) { background: #10cfa8; }
  button.ghost { padding: 4px 8px; font-size: 11.5px; }
  button.danger { border-color: rgba(231,76,60,.45); color: #ff8e83; }

  .pills { display: grid; grid-template-columns: 1fr 1fr; gap: 6px; margin-bottom: 8px; }
  .pill {
    text-align: left; padding: 7px 9px; border-radius: 8px;
    background: var(--card); border: 1px solid var(--border);
  }
  .pill.active {
    border-color: var(--accent); background: var(--accent-dim);
  }
  .pill .p-name { font-weight: 600; font-size: 12px; display: block; }
  .pill .p-desc { font-size: 10.5px; color: var(--muted); display: block; margin-top: 1px; }

  .hint {
    font-size: 11px; color: var(--warn); background: var(--warn-dim);
    padding: 5px 8px; border-radius: 6px; margin-top: 4px; display: none;
  }
  .hint a { color: #ffd17a; cursor: pointer; text-decoration: underline; margin-left: 6px; }
  .check-row { display: flex; align-items: center; justify-content: space-between; font-size: 12px; }
  .check-row label { display: flex; align-items: center; gap: 6px; cursor: pointer; }

  .progress-wrap { display: none; margin-top: 8px; }
  .progress-bar { height: 6px; border-radius: 999px; background: var(--card); overflow: hidden; }
  .progress-fill { height: 100%; width: 0%; background: var(--accent); transition: width .2s; }
  .progress-text { font-size: 11px; color: var(--muted); margin-top: 4px; display: flex; justify-content: space-between; }

  .summary-grid {
    display: grid; grid-template-columns: 1fr 1fr 1fr; gap: 6px; margin-bottom: 8px;
  }
  .kpi {
    background: var(--card); border-radius: 8px; padding: 7px 8px; text-align: center;
  }
  .kpi .k-val { font-size: 15px; font-weight: 700; color: var(--accent); }
  .kpi .k-val.warn { color: var(--warn); }
  .kpi .k-lbl { font-size: 10.5px; color: var(--muted); margin-top: 1px; }

  .cand-card {
    background: var(--card); border: 1px solid var(--border); border-radius: 9px;
    padding: 9px 10px; margin-bottom: 8px; cursor: pointer;
    transition: border-color .15s, background .15s;
  }
  .cand-card:hover { background: var(--card-hover); border-color: #5b6370; }
  .cand-card.applied { border-color: var(--accent); box-shadow: 0 0 0 1px var(--accent-dim); }
  .cand-top { display: flex; align-items: center; gap: 9px; }
  .thumb {
    width: 48px; height: 48px; border-radius: 6px; background: #191a1d;
    border: 1px solid var(--border); flex-shrink: 0; image-rendering: pixelated;
  }
  .cand-main { flex: 1; min-width: 0; }
  .cand-head { display: flex; align-items: center; justify-content: space-between; gap: 6px; }
  .cand-rank { font-weight: 700; font-size: 12.5px; }
  .tag {
    font-size: 10.5px; padding: 1px 6px; border-radius: 999px; font-weight: 600;
  }
  .tag.ok { background: var(--accent-dim); color: var(--accent); }
  .tag.warn { background: var(--warn-dim); color: var(--warn); }
  .tag.bad { background: var(--danger-dim); color: #ff8e83; }
  .cand-stats {
    display: flex; flex-wrap: wrap; gap: 4px 10px; margin-top: 4px;
    font-size: 11px; color: var(--muted);
  }
  .cand-stats b { color: var(--text); font-weight: 600; }
  .delta-good { color: var(--accent); font-weight: 600; }
  .delta-bad { color: #ff8e83; font-weight: 600; }
  .cand-angles { font-size: 10.5px; color: #808794; margin-top: 3px; font-family: Consolas, monospace; }

  .legend { display: flex; gap: 10px; font-size: 10.5px; color: var(--muted); margin: 4px 0 8px; flex-wrap: wrap; }
  .dot { display: inline-block; width: 8px; height: 8px; border-radius: 2px; margin-right: 4px; vertical-align: middle; }

  .rec-banner {
    background: var(--accent-dim); border: 1px solid rgba(0, 184, 148, 0.38);
    border-radius: 8px; padding: 8px 10px; margin-bottom: 8px;
    display: flex; flex-direction: column; gap: 5px;
  }
  .rec-top { display: flex; align-items: center; justify-content: space-between; gap: 8px; }
  .rec-val { font-size: 13px; font-weight: 700; color: var(--accent); }
  .rec-reason { font-size: 11px; color: var(--text); opacity: .88; }
  .rec-warn { font-size: 11px; color: #ffd17a; }
  .rec-status { font-size: 11px; color: var(--accent); display: none; }

  .slice-box {
    background: var(--card); border-radius: 8px; padding: 8px 10px;
    font-size: 11.5px; margin-top: 8px; display: none;
  }
  .err {
    background: var(--danger-dim); border: 1px solid rgba(231,76,60,.45);
    color: #ffb8b1; border-radius: 8px; padding: 8px 10px; font-size: 11.5px;
    margin-bottom: 10px; display: none; white-space: pre-wrap;
  }
  .tabs {
    display: grid; grid-template-columns: 1fr 1fr; gap: 6px; margin-top: 9px;
    background: var(--bg); padding: 3px; border-radius: 9px; border: 1px solid var(--border);
  }
  .tab-btn {
    border: none; background: transparent; color: var(--muted);
    padding: 6px 8px; border-radius: 7px; font-weight: 600; font-size: 12px;
  }
  .tab-btn:hover:not(:disabled) { background: var(--card); color: var(--text); }
  .tab-btn.active { background: var(--accent); color: #0b1f1a; }
  .cut-thumb {
    width: 68px; height: 68px; border-radius: 7px; background: #191a1d;
    border: 1px solid var(--border); flex-shrink: 0; object-fit: cover;
  }
  .cut-tip {
    font-size: 11.5px; color: var(--muted); background: var(--card);
    border-radius: 7px; padding: 7px 9px; margin-bottom: 8px; line-height: 1.5;
  }
  .cut-actions { display: flex; justify-content: flex-end; gap: 6px; margin-top: 7px; }
  .cut-status {
    background: var(--accent-dim); border: 1px solid rgba(0,184,148,.4);
    color: #8af7dc; border-radius: 8px; padding: 8px 10px; font-size: 11.5px;
    margin-bottom: 8px; display: none; line-height: 1.5;
  }
  footer {
    padding: 8px 14px; background: var(--panel); border-top: 1px solid var(--border);
    display: flex; gap: 8px;
  }
  footer button { flex: 1; }
</style>
</head>
<body>
  <header>
    <div class="title-row">
      <h1>最佳打印角度 · 智能切件</h1>
      <span class="badge">方案 A · 实时联动</span>
    </div>
    <p class="sub">全向姿态寻优 + 智能 1 刀切件平放 · 稳健优先降支撑</p>
    <div class="tabs">
      <button id="tabOrient" class="tab-btn active" type="button">旋转定向</button>
      <button id="tabCut" class="tab-btn" type="button">智能 1 刀切件</button>
    </div>
  </header>

  <div id="scroll">
    <div id="err" class="err"></div>

    <div class="section">
      <div class="sec-title">
        <span>1. 目标模型</span>
        <button id="refreshBtn" class="ghost" type="button">刷新盘面</button>
      </div>
      <div class="row">
        <select id="objSelect"></select>
      </div>
      <div id="objMeta" style="font-size:11px;color:var(--muted);">正在读取当前盘面对象…</div>
    </div>

    <div id="orientControls" class="section">
      <div class="sec-title"><span>2. 优化策略（可切换）</span></div>
      <div class="pills" id="strategyPills">
        <button type="button" class="pill active" data-strategy="balanced">
          <span class="p-name">稳健降支撑（推荐）</span>
          <span class="p-desc">保证打印成功前提下减少支撑</span>
        </button>
        <button type="button" class="pill" data-strategy="min_support">
          <span class="p-name">最少支撑用料</span>
          <span class="p-desc">优先压低支撑体积与耗材</span>
        </button>
        <button type="button" class="pill" data-strategy="min_scar">
          <span class="p-name">外观优先</span>
          <span class="p-desc">尽量避开外表面与落模印记</span>
        </button>
        <button type="button" class="pill" data-strategy="fast_print">
          <span class="p-name">低高度省时</span>
          <span class="p-desc">兼顾减少支撑与降低层数</span>
        </button>
      </div>

      <div class="row" style="margin-top:4px;">
        <span style="min-width:68px;">搜索精度</span>
        <select id="precisionSelect">
          <option value="fast">快速 (~2s · 160向)</option>
          <option value="standard" selected>标准 (~4s · 320向)</option>
          <option value="fine">精细 (~8s · 520向)</option>
        </select>
      </div>
      <div class="check-row" style="margin-top:6px;">
        <label><input id="bpoCheck" type="checkbox" checked /> 仅在打印板上生成支撑（绕行惩罚）</label>
      </div>
      <div class="check-row" style="margin-top:5px;">
        <label><input id="critModeCheck" type="checkbox" /> 仅对极简模型尝试「仅支撑关键区域」寻优（复杂手办不建议）</label>
      </div>

      <div class="row" style="margin-top:10px;">
        <button id="runBtn" class="primary" style="flex:1;" type="button">开始计算最佳角度</button>
        <button id="cancelBtn" class="danger" style="display:none;" type="button">取消</button>
      </div>

      <div id="progressWrap" class="progress-wrap">
        <div class="progress-bar"><div id="progressFill" class="progress-fill"></div></div>
        <div class="progress-text"><span id="progressMsg">准备中…</span><span id="progressPct">0%</span></div>
      </div>
    </div>

    <div id="cutControls" class="section" style="display:none;">
      <div class="sec-title"><span>2. 智能 1 刀切件设置</span></div>
      <div class="cut-tip">
        算法在模型自身 3D 空间全向搜索最优剖切面（<b>无需预先手动旋转凑切分角度</b>）；执行后原件自动移除并替换为 A/B 分块与定位销，随后逐块择优定向并调用原生排盘，<b>完整保留多色涂色</b>，支持 <b>Ctrl+Z</b> 撤销。
      </div>
      <div class="row">
        <span style="min-width:68px;">搜索精度</span>
        <select id="cutPrecisionSelect">
          <option value="fast">快速（24 法向 × 13 位移）</option>
          <option value="standard" selected>标准（42 法向 × 17 位移）</option>
          <option value="fine">精细（64 法向 × 21 位移）</option>
        </select>
      </div>
      <div class="row">
        <span style="min-width:68px;">定位销钉</span>
        <select id="connectorModeSelect">
          <option value="dowel" selected>独立销钉 Dowel（推荐·两半均平放）</option>
          <option value="plug">一体插头 Plug（免打销钉·A孔B柱）</option>
          <option value="none">不添加（纯平面胶粘）</option>
        </select>
      </div>
      <div class="row">
        <span style="min-width:68px;">切后摆放</span>
        <select id="postCutModeSelect">
          <option value="smart" selected>智能择优：切面平放 + 逐块精调（推荐）</option>
          <option value="place_on_cut">全部切面平放着床</option>
          <option value="auto_orient">每块独立全向最佳打印角度</option>
        </select>
      </div>
      <div class="check-row" style="margin-top:6px;">
        <label><input id="autoArrangeCheck" type="checkbox" checked /> 切完自动调用原生排盘（防碰撞、防越界、自动分盘）</label>
      </div>
      <div class="row" style="margin-top:10px;">
        <button id="runCutBtn" class="primary" style="flex:1;" type="button">开始搜索最优 1 刀切面</button>
        <button id="cancelCutBtn" class="danger" style="display:none;" type="button">取消</button>
      </div>
      <div id="cutProgressWrap" class="progress-wrap">
        <div class="progress-bar"><div id="cutProgressFill" class="progress-fill"></div></div>
        <div class="progress-text"><span id="cutProgressMsg">准备中…</span><span id="cutProgressPct">0%</span></div>
      </div>
    </div>

    <div id="resultSection" class="section" style="display:none;">
      <div class="sec-title">
        <span>3. 推荐姿态对比（点击卡片实时预览）</span>
        <span id="elapsedLabel" style="font-weight:400;"></span>
      </div>
      <div class="summary-grid" id="summaryGrid"></div>
      <div id="recBanner" class="rec-banner" style="display:none;">
        <div class="rec-top">
          <span id="recTitle" class="rec-val">防炒面配套工艺建议</span>
          <button id="applyThreshBtn" class="ghost" type="button">一键应用稳妥工艺</button>
        </div>
        <div id="recReason" class="rec-reason"></div>
        <div id="recCrit" class="rec-reason"></div>
        <div id="recSafe" class="rec-reason"></div>
        <div id="recWarn" class="rec-warn" style="display:none;"></div>
        <div id="recStatus" class="rec-status"></div>
      </div>
      <div class="legend">
        <span><i class="dot" style="background:#3e4652;"></i>安全区</span>
        <span><i class="dot" style="background:#f1c40f;"></i>轻悬垂</span>
        <span><i class="dot" style="background:#e67e22;"></i>重悬垂</span>
        <span><i class="dot" style="background:#e74c3c;"></i>落模/遮挡</span>
      </div>
      <div id="candList"></div>
      <div id="sliceBox" class="slice-box"></div>
    </div>

    <div id="cutResultSection" class="section" style="display:none;">
      <div class="sec-title">
        <span>3. 推荐 1 刀切件方案（切面平放对比）</span>
        <span id="cutElapsedLabel" style="font-weight:400;"></span>
      </div>
      <div class="summary-grid" id="cutSummaryGrid"></div>
      <div id="cutStatus" class="cut-status"></div>
      <div class="legend">
        <span><i class="dot" style="background:#d99a86;"></i>A 件 (+法向)</span>
        <span><i class="dot" style="background:#7eb2e8;"></i>B 件 (-法向)</span>
        <span><i class="dot" style="background:#00f5c8;"></i>剖切平面位置</span>
      </div>
      <div id="cutList"></div>
    </div>
  </div>

  <footer id="orientFooter">
    <button id="restoreBtn" type="button" disabled>恢复原角度</button>
    <button id="sliceBtn" type="button" disabled>实测当前</button>
    <button id="verifyTop3Btn" class="primary" type="button" disabled>切片终审 Top 3</button>
  </footer>
  <footer id="cutFooter" style="display:none;">
    <button id="cutRefreshBtn" type="button">刷新盘面</button>
    <button id="goOrientBtn" type="button">切换到「旋转定向」</button>
  </footer>

<script>
  var state = {
    activeTab: "orient",
    objects: [],
    strategy: "balanced",
    selectedObjectId: null,
    globalOverhangAngle: 30,
    globalCriticalOnly: false,
    baseline: null,
    candidates: [],
    cutBaseline: null,
    cutCandidates: [],
    cutObjectId: null,
    appliedKey: null,
    activeRecDeg: 30,
    activeRecCrit: false,
    activeRecBpo: true,
    activeRecBrim: false,
    realMetrics: {},
    winnerKey: null,
    verifyQueue: [],
    verifyActive: false,
    verifyIdx: -1,
    busy: false
  };

  var errBox = document.getElementById("err");
  var tabOrient = document.getElementById("tabOrient");
  var tabCut = document.getElementById("tabCut");
  var orientControls = document.getElementById("orientControls");
  var cutControls = document.getElementById("cutControls");
  var orientFooter = document.getElementById("orientFooter");
  var cutFooter = document.getElementById("cutFooter");
  var objSelect = document.getElementById("objSelect");
  var objMeta = document.getElementById("objMeta");
  var precisionSelect = document.getElementById("precisionSelect");
  var cutPrecisionSelect = document.getElementById("cutPrecisionSelect");
  var connectorModeSelect = document.getElementById("connectorModeSelect");
  var postCutModeSelect = document.getElementById("postCutModeSelect");
  var autoArrangeCheck = document.getElementById("autoArrangeCheck");
  var bpoCheck = document.getElementById("bpoCheck");
  var critModeCheck = document.getElementById("critModeCheck");
  var runBtn = document.getElementById("runBtn");
  var cancelBtn = document.getElementById("cancelBtn");
  var runCutBtn = document.getElementById("runCutBtn");
  var cancelCutBtn = document.getElementById("cancelCutBtn");
  var progressWrap = document.getElementById("progressWrap");
  var progressFill = document.getElementById("progressFill");
  var progressMsg = document.getElementById("progressMsg");
  var progressPct = document.getElementById("progressPct");
  var cutProgressWrap = document.getElementById("cutProgressWrap");
  var cutProgressFill = document.getElementById("cutProgressFill");
  var cutProgressMsg = document.getElementById("cutProgressMsg");
  var cutProgressPct = document.getElementById("cutProgressPct");
  var resultSection = document.getElementById("resultSection");
  var cutResultSection = document.getElementById("cutResultSection");
  var summaryGrid = document.getElementById("summaryGrid");
  var cutSummaryGrid = document.getElementById("cutSummaryGrid");
  var cutStatus = document.getElementById("cutStatus");
  var cutList = document.getElementById("cutList");
  var cutElapsedLabel = document.getElementById("cutElapsedLabel");
  var recBanner = document.getElementById("recBanner");
  var recTitle = document.getElementById("recTitle");
  var recReason = document.getElementById("recReason");
  var recCrit = document.getElementById("recCrit");
  var recSafe = document.getElementById("recSafe");
  var recWarn = document.getElementById("recWarn");
  var recStatus = document.getElementById("recStatus");
  var applyThreshBtn = document.getElementById("applyThreshBtn");
  var candList = document.getElementById("candList");
  var elapsedLabel = document.getElementById("elapsedLabel");
  var restoreBtn = document.getElementById("restoreBtn");
  var sliceBtn = document.getElementById("sliceBtn");
  var verifyTop3Btn = document.getElementById("verifyTop3Btn");
  var sliceBox = document.getElementById("sliceBox");

  function switchTab(tab) {
    if (state.busy || state.verifyActive) return;
    state.activeTab = tab;
    var isCut = (tab === "cut");
    tabOrient.classList.toggle("active", !isCut);
    tabCut.classList.toggle("active", isCut);
    orientControls.style.display = isCut ? "none" : "block";
    cutControls.style.display = isCut ? "block" : "none";
    resultSection.style.display = (!isCut && state.baseline) ? "block" : "none";
    cutResultSection.style.display = (isCut && state.cutBaseline) ? "block" : "none";
    orientFooter.style.display = isCut ? "none" : "flex";
    cutFooter.style.display = isCut ? "flex" : "none";
    showErr("");
  }

  function showErr(msg) {
    if (!msg) { errBox.style.display = "none"; errBox.textContent = ""; return; }
    errBox.style.display = "block";
    errBox.textContent = msg;
    var sc = document.getElementById("scroll");
    if (sc) sc.scrollTop = 0;
  }

  function setBusy(flag) {
    state.busy = flag;
    runBtn.disabled = flag || state.objects.length === 0;
    runCutBtn.disabled = flag || state.objects.length === 0;
    cancelBtn.style.display = (flag && state.activeTab === "orient") ? "inline-block" : "none";
    cancelCutBtn.style.display = (flag && state.activeTab === "cut") ? "inline-block" : "none";
    tabOrient.disabled = flag;
    tabCut.disabled = flag;
    objSelect.disabled = flag;
  }

  function currentObj() {
    var id = Number(objSelect.value);
    for (var i = 0; i < state.objects.length; i++) {
      if (state.objects[i].id === id) return state.objects[i];
    }
    return null;
  }

  function updateObjMeta() {
    var obj = currentObj();
    if (!obj) {
      objMeta.textContent = "盘面上没有可处理的模型，请先导入 3MF/STL 后点刷新。";
      runBtn.disabled = true;
      runCutBtn.disabled = true;
      return;
    }
    state.selectedObjectId = obj.id;
    runBtn.disabled = state.busy;
    runCutBtn.disabled = state.busy;
    objMeta.textContent =
      "面数: " + obj.facets.toLocaleString() +
      " · 尺寸: " + obj.size_mm.join(" × ") + " mm" +
      " · 当前角: (" + obj.rotation_deg.join("°, ") + "°)";
  }

  function updateThresholdBanner(item) {
    if (!item) { recBanner.style.display = "none"; return; }
    var rec = item.recommended_threshold_deg || 30;
    var recCritFlag = Boolean(item.critical_only_recommend);
    var recBpoFlag = (item.self_shadow_cm2 || 0) < 2.5;
    var recBrimFlag = Boolean(item.brim_suggested);
    state.activeRecDeg = rec;
    state.activeRecCrit = recCritFlag;
    state.activeRecBpo = recBpoFlag;
    state.activeRecBrim = recBrimFlag;
    recBanner.style.display = "flex";
    recTitle.textContent = "推荐阈值 " + rec + "° · 仅关键区域：" + (item.critical_only_label || "建议关闭");
    recReason.textContent = "悬垂阈值：" + (item.threshold_reason || "");
    recCrit.textContent = "关键区域：" + (item.critical_only_reason || "");
    var safeParts = [];
    safeParts.push(recBpoFlag ? "仅打印板支撑：可开启" : "仅打印板支撑：建议关闭（遮挡悬垂 " + item.self_shadow_cm2 + " cm²，防内部漏托炒面）");
    if (recBrimFlag) safeParts.push("Brim 外裙边：建议 8mm（防脱床倾倒）");
    recSafe.textContent = "防炒面护栏：" + safeParts.join(" · ");
    recStatus.style.display = "none";

    var obj = currentObj();
    var warns = [];
    if (obj && obj.object_overhang_angle !== null && obj.object_overhang_angle !== undefined &&
        Math.abs(obj.object_overhang_angle - rec) >= 5) {
      warns.push("对象单独覆写了悬垂阈值 " + obj.object_overhang_angle + "°（建议改为 " + rec + "° 或取消覆写）");
    }
    if (obj && obj.object_critical_only !== null && obj.object_critical_only !== undefined &&
        obj.object_critical_only !== recCritFlag) {
      warns.push("对象单独覆写了「仅支撑关键区域」=" + (obj.object_critical_only ? "开" : "关") + "（请在左侧「对象」面板同步）");
    }
    if (warns.length > 0) {
      recWarn.style.display = "block";
      recWarn.textContent = "注意：" + warns.join("；");
    } else {
      recWarn.style.display = "none";
    }
  }

  function drawHeatmap(canvas, hm) {
    var ctx = canvas.getContext("2d");
    var w = hm.w || 24, h = hm.h || 24;
    canvas.width = w; canvas.height = h;
    var palette = ["#191a1d", "#3e4652", "#f1c40f", "#e67e22", "#e74c3c"];
    for (var y = 0; y < h; y++) {
      var row = hm.cells[y];
      for (var x = 0; x < w; x++) {
        ctx.fillStyle = palette[row[x] || 0];
        ctx.fillRect(x, y, 1, 1);
      }
    }
  }

  function fmtDelta(val, unit, invertGood) {
    if (val === null || val === undefined) return "";
    var sign = val > 0 ? "+" : "";
    var good = invertGood ? val <= 0 : val >= 0;
    var cls = Math.abs(val) < 0.5 ? "" : (good ? "delta-good" : "delta-bad");
    return " <span class='" + cls + "'>(" + sign + val.toFixed(1) + unit + ")</span>";
  }

  function makeCard(item, key) {
    var div = document.createElement("div");
    div.className = "cand-card" + (state.appliedKey === key ? " applied" : "");
    var tagCls = !item.fits_bed ? "bad" : (item.stability_score >= 65 ? "ok" : (item.stability_score >= 42 ? "warn" : "bad"));
    var title = item.is_current ? "原始姿态（基准）" : ("#" + item.rank + " " + item.label);
    if (state.winnerKey === key) title += " ★切片终审胜出";
    var deltaSup = item.is_current ? "" : fmtDelta(item.delta_support_pct, "%", true);
    var deltaOvh = item.is_current ? "" : fmtDelta(item.delta_overhang_pct, "%", true);
    var rm = state.realMetrics[key];
    var realRow = rm
      ? "<div class='cand-stats' style='color:#00b894;margin-top:3px;'>" +
          "<span>实测支撑 <b>" + rm.support_cm3 + " cm³ (" + rm.support_grams + "g)</b></span>" +
          "<span>首层接地 <b>" + rm.first_layer_cm2 + " cm²</b></span>" +
          "<span>翘边风险 <b>" + rm.curl_len_mm + " mm</b></span>" +
        "</div>"
      : "";

    div.innerHTML =
      "<div class='cand-top'>" +
        "<canvas class='thumb'></canvas>" +
        "<div class='cand-main'>" +
          "<div class='cand-head'>" +
            "<span class='cand-rank'>" + title + "</span>" +
            "<span class='tag " + tagCls + "'>" + item.stability_label + " " + item.stability_score + "</span>" +
          "</div>" +
          "<div class='cand-stats'>" +
            "<span>支撑约 <b>" + item.support_cm3 + " cm³</b>" + deltaSup + "</span>" +
            "<span>悬垂 <b>" + item.overhang_cm2 + " cm²</b>" + deltaOvh + "</span>" +
            "<span>落模 <b>" + item.self_shadow_cm2 + " cm²</b></span>" +
            "<span>高度 <b>" + item.height_mm + " mm</b></span>" +
            "<span>悬空岛 <b>" + item.island_count + "</b></span>" +
            "<span>推荐阈值 <b>" + (item.recommended_threshold_deg || 30) + "°</b></span>" +
            "<span>关键区域 <b>" + (item.critical_only_label || "-") + "</b></span>" +
          "</div>" +
          realRow +
          "<div class='cand-angles'>Rx " + item.euler_deg[0] + "° · Ry " + item.euler_deg[1] + "° · Rz " + item.euler_deg[2] + "°" +
            (item.brim_suggested ? " · 建议 Brim" : "") + "</div>" +
        "</div>" +
      "</div>";

    var canvas = div.querySelector("canvas");
    if (item.heatmap && item.heatmap.cells) drawHeatmap(canvas, item.heatmap);
    div.onclick = function () {
      if (state.verifyActive) return;
      state.appliedKey = key;
      renderResults();
      updateThresholdBanner(item);
      window.orca.postMessage({
        cmd: "apply",
        object_id: state.selectedObjectId,
        euler_rad: item.euler_rad,
        label: title,
        take_snapshot: true
      });
    };
    return div;
  }

  function renderResults() {
    if (!state.baseline) return;
    resultSection.style.display = "block";
    var best = state.candidates[0] || state.baseline;
    var supPct = best.delta_support_pct || 0;
    var ovhPct = best.delta_overhang_pct || 0;
    summaryGrid.innerHTML =
      "<div class='kpi'><div class='k-val'>" + (supPct <= 0 ? supPct.toFixed(0) : "+" + supPct.toFixed(0)) + "%</div><div class='k-lbl'>预计支撑体积</div></div>" +
      "<div class='kpi'><div class='k-val'>" + (ovhPct <= 0 ? ovhPct.toFixed(0) : "+" + ovhPct.toFixed(0)) + "%</div><div class='k-lbl'>悬垂接触面积</div></div>" +
      "<div class='kpi'><div class='k-val" + (best.stability_score < 62 ? " warn" : "") + "'>" + best.stability_score + "/100</div><div class='k-lbl'>打印稳健度</div></div>";

    var activeItem = best;
    if (state.appliedKey && state.appliedKey.indexOf("cand-") === 0) {
      var ci = Number(state.appliedKey.slice(5));
      if (state.candidates[ci]) activeItem = state.candidates[ci];
    }
    updateThresholdBanner(activeItem);

    candList.innerHTML = "";
    for (var i = 0; i < state.candidates.length; i++) {
      candList.appendChild(makeCard(state.candidates[i], "cand-" + i));
    }
    candList.appendChild(makeCard(state.baseline, "base"));
    restoreBtn.disabled = state.verifyActive;
    sliceBtn.disabled = state.verifyActive;
    verifyTop3Btn.disabled = state.verifyActive || state.candidates.length === 0;
  }

  function itemByKey(key) {
    if (key === "base") return state.baseline;
    if (key && key.indexOf("cand-") === 0) return state.candidates[Number(key.slice(5))] || null;
    return null;
  }

  function runNextVerify() {
    state.verifyIdx += 1;
    if (state.verifyIdx >= state.verifyQueue.length) {
      // Pick best verified candidate by real_score
      state.verifyActive = false;
      verifyTop3Btn.textContent = "切片终审 Top 3";
      var bestKey = null;
      var bestScore = Infinity;
      for (var i = 0; i < state.verifyQueue.length; i++) {
        var k = state.verifyQueue[i];
        var m = state.realMetrics[k];
        if (m && m.real_score < bestScore) {
          bestScore = m.real_score;
          bestKey = k;
        }
      }
      if (bestKey) {
        state.winnerKey = bestKey;
        state.appliedKey = bestKey;
        var winItem = itemByKey(bestKey);
        var wm = state.realMetrics[bestKey];
        if (winItem) {
          window.orca.postMessage({
            cmd: "apply",
            object_id: state.selectedObjectId,
            euler_rad: winItem.euler_rad,
            label: "#" + winItem.rank + " 切片终审胜出",
            take_snapshot: true
          });
        }
        sliceBox.style.display = "block";
        sliceBox.innerHTML =
          "<b>切片终审完成！胜出：#" + (winItem ? winItem.rank : "1") + "</b><br/>" +
          "实测支撑 <b>" + wm.support_cm3 + " cm³ (" + wm.support_grams + " g)</b> · 首层接地 <b>" +
          wm.first_layer_cm2 + " cm²</b> · 翘边风险 <b>" + wm.curl_len_mm + " mm</b>" +
          (wm.warnings && wm.warnings.length ? "<br/><span style='color:#ffd17a;'>" + wm.warnings.join("；") + "</span>" : "");
      }
      renderResults();
      return;
    }
    var curKey = state.verifyQueue[state.verifyIdx];
    var curItem = itemByKey(curKey);
    if (!curItem) { runNextVerify(); return; }
    state.appliedKey = curKey;
    renderResults();
    sliceBox.style.display = "block";
    sliceBox.textContent = "切片终审 (" + (state.verifyIdx + 1) + "/" + state.verifyQueue.length + ")：正在旋转并真实切片 #" + curItem.rank + "…";
    window.orca.postMessage({
      cmd: "apply_and_slice",
      object_id: state.selectedObjectId,
      euler_rad: curItem.euler_rad,
      label: "#" + curItem.rank
    });
  }

  function onHost(data) {
    if (!data || !data.cmd) return;
    if (data.cmd === "scene") {
      showErr("");
      state.objects = data.objects || [];
      if (typeof data.global_overhang_angle === "number") state.globalOverhangAngle = data.global_overhang_angle;
      if (typeof data.global_critical_only === "boolean") {
        state.globalCriticalOnly = data.global_critical_only;
        critModeCheck.checked = data.global_critical_only;
      }
      if (typeof data.build_plate_only === "boolean") bpoCheck.checked = data.build_plate_only;
      objSelect.innerHTML = "";
      var chosen = null;
      for (var i = 0; i < state.objects.length; i++) {
        var o = state.objects[i];
        var opt = document.createElement("option");
        opt.value = String(o.id);
        opt.textContent = o.name + " (" + o.facets.toLocaleString() + " 面)";
        if (o.is_locked || chosen === null) chosen = String(o.id);
        objSelect.appendChild(opt);
      }
      if (chosen !== null) objSelect.value = chosen;
      updateObjMeta();
      return;
    }
    if (data.cmd === "progress") {
      var pPct = Math.max(0, Math.min(100, data.pct || 0));
      if (state.activeTab === "cut") {
        cutProgressWrap.style.display = "block";
        cutProgressFill.style.width = pPct + "%";
        cutProgressMsg.textContent = data.text || "搜索中…";
        cutProgressPct.textContent = pPct + "%";
      } else {
        progressWrap.style.display = "block";
        progressFill.style.width = pPct + "%";
        progressMsg.textContent = data.text || "计算中…";
        progressPct.textContent = pPct + "%";
      }
      return;
    }
    if (data.cmd === "cut_results") {
      setBusy(false);
      cutProgressWrap.style.display = "none";
      state.cutBaseline = data.baseline;
      state.cutCandidates = data.candidates || [];
      state.cutObjectId = data.object_id;
      cutElapsedLabel.textContent = "用时 " + data.elapsed_sec + "s";
      cutStatus.style.display = "none";
      renderCutResults();
      return;
    }
    if (data.cmd === "post_cut_orient_ready") {
      window.orca.postMessage({
        cmd: "finish_cut_pipeline",
        actions: data.actions || [],
        piece_notes: data.piece_notes || [],
        auto_arrange: Boolean(data.auto_arrange),
        cut_meta: data.cut_meta || {}
      });
      return;
    }
    if (data.cmd === "cut_applied") {
      setBusy(false);
      cutProgressWrap.style.display = "none";
      showErr("");
      cutStatus.style.display = "block";
      var names = (data.object_names && data.object_names.length) ? data.object_names.join("、") : (data.created_count + " 个分件");
      var pinNote = (data.connector_count && data.connector_count > 0)
        ? ("<br/>已自动生成 <b>" + data.connector_count + " 处定位连接器</b>（公差 0.15mm，粘合时一插即对齐）。")
        : "";
      var notesHtml = (data.piece_notes && data.piece_notes.length)
        ? ("<br/>" + data.piece_notes.join("<br/>"))
        : "";
      var bedNote = data.arranged
        ? "<br/>已自动触发原生排盘（无碰撞、无越界）；按 <b>Ctrl+Z</b> 可逐步撤销。"
        : (data.all_inside_plate === false
          ? "<br/><span style='color:#ffd17a;'>提示：两半总占地接近单盘上限，建议按键盘 <b>A</b> 键自动排布或分盘打印。</span>"
          : "<br/>所有分件已居中排入热床安全区内；按 <b>Ctrl+Z</b> 可一键撤销。");
      cutStatus.innerHTML =
        "<b>原件已移除并完成智能切件！</b>生成分件：<b>" + names + "</b>。" + pinNote + notesHtml + bedNote;
      return;
    }
    if (data.cmd === "results") {
      setBusy(false);
      progressWrap.style.display = "none";
      state.baseline = data.baseline;
      state.candidates = data.candidates || [];
      state.appliedKey = "base";
      state.realMetrics = {};
      state.winnerKey = null;
      state.verifyActive = false;
      elapsedLabel.textContent = "用时 " + data.elapsed_sec + "s";
      renderResults();
      return;
    }
    if (data.cmd === "applied") {
      showErr("");
      if (data.size_mm) {
        objMeta.textContent = "已应用：" + (data.label || "") + " · 新尺寸: " + data.size_mm.join(" × ") + " mm（支持 Ctrl+Z 撤销）";
      }
      return;
    }
    if (data.cmd === "threshold_applied") {
      state.globalOverhangAngle = data.angle;
      recStatus.style.display = "block";
      recStatus.textContent = data.message || ("已同步稳妥工艺参数（阈值 " + data.angle + "°）");
      return;
    }
    if (data.cmd === "slice_result") {
      if (state.appliedKey) state.realMetrics[state.appliedKey] = data;
      if (state.verifyActive) {
        renderResults();
        setTimeout(runNextVerify, 300);
        return;
      }
      renderResults();
      sliceBox.style.display = "block";
      var warnHtml = (data.warnings && data.warnings.length)
        ? "<br/><span style='color:#ffd17a;'>防炒面提醒：" + data.warnings.join("；") + "</span>"
        : "<br/><span style='color:#00b894;'>防炒面检查：首层接地与翘边指标良好。</span>";
      sliceBox.innerHTML =
        "<b>真实切片实测：</b>支撑挤出 <b>" + data.support_cm3 + " cm³</b>（约 <b>" +
        data.support_grams + " g</b>） · 首层接地 <b>" + data.first_layer_cm2 + " cm²</b> · 翘边风险 <b>" +
        data.curl_len_mm + " mm</b> · 层数 " + data.model_layers + warnHtml;
      sliceBtn.disabled = false;
      sliceBtn.textContent = "实测当前";
      return;
    }
    if (data.cmd === "slice_status") {
      sliceBox.style.display = "block";
      sliceBox.textContent = data.text || "正在切片…";
      if (data.polling && state.selectedObjectId) {
        setTimeout(function () {
          window.orca.postMessage({ cmd: "slice_poll", object_id: state.selectedObjectId, attempt: (data.attempt || 0) + 1 });
        }, 700);
      } else if (data.polling === false) {
        state.verifyActive = false;
        sliceBtn.disabled = false;
        sliceBtn.textContent = "实测当前";
        verifyTop3Btn.disabled = !state.candidates.length;
        verifyTop3Btn.textContent = "切片终审 Top 3";
      }
      return;
    }
    if (data.cmd === "cancelled") {
      setBusy(false);
      state.verifyActive = false;
      progressWrap.style.display = "none";
      cutProgressWrap.style.display = "none";
      return;
    }
    if (data.cmd === "error") {
      setBusy(false);
      state.verifyActive = false;
      progressWrap.style.display = "none";
      cutProgressWrap.style.display = "none";
      sliceBtn.disabled = !state.baseline;
      sliceBtn.textContent = "实测当前";
      verifyTop3Btn.disabled = !state.candidates.length;
      verifyTop3Btn.textContent = "切片终审 Top 3";
      showErr(data.text || "发生错误");
    }
  }

  function makeCutCard(item) {
    var div = document.createElement("div");
    div.className = "cand-card";
    div.style.cursor = "default";
    var deltaSup = fmtDelta(item.delta_support_pct, "%", true);
    var deltaOvh = fmtDelta(item.delta_overhang_pct, "%", true);
    var thumbHtml = item.preview_b64
      ? "<img class='cut-thumb' src='" + item.preview_b64 + "' alt='切面预览' />"
      : "<div class='cut-thumb'></div>";
    var pins = item.pin_sites || [];
    var pinTxt = pins.length > 0
      ? ("自动 " + pins.length + " 销钉 (Ø" + (pins[0].radius * 2).toFixed(1) + "×" + pins[0].depth + "mm)")
      : (item.pin_radius_mm >= 3.0 ? ("截面空间 R" + item.pin_radius_mm + "mm") : "薄壁（建议胶粘）");
    var fragTxt = item.comp_a + "+" + item.comp_b + " 件" + (item.tiny_total > 0 ? (" · 碎件 " + item.tiny_total) : " · 0 碎件");

    div.innerHTML =
      "<div class='cand-top'>" +
        thumbHtml +
        "<div class='cand-main'>" +
          "<div class='cand-head'>" +
            "<span class='cand-rank'>#" + item.rank + " " + item.label + "</span>" +
            "<span class='tag " + item.quality_cls + "'>" + item.quality_tag + "</span>" +
          "</div>" +
          "<div class='cand-stats'>" +
            "<span>总支撑 <b>" + item.support_cm3 + " cm³</b>" + deltaSup + "</span>" +
            "<span>平底着床 <b>" + item.cut_area_cm2 + " cm²</b></span>" +
            "<span>占比 <b>A " + (item.piece_a_pct || 50) + "% / B " + (item.piece_b_pct || 50) + "%</b></span>" +
            "<span>高度 <b>" + item.height_a_mm + " + " + item.height_b_mm + " mm</b></span>" +
            "<span>连通 <b>" + fragTxt + "</b></span>" +
            "<span>定位 <b>" + pinTxt + "</b></span>" +
          "</div>" +
          "<div class='cut-actions'>" +
            "<button type='button' class='primary ghost exec-cut-btn'>一键切割 · 逐块优化并排盘</button>" +
          "</div>" +
        "</div>" +
      "</div>";

    var execBtn = div.querySelector(".exec-cut-btn");
    execBtn.onclick = function () {
      if (state.busy) return;
      var targetId = state.cutObjectId || state.selectedObjectId;
      if (!targetId) return;
      showErr("");
      setBusy(true);
      cutProgressWrap.style.display = "block";
      cutProgressFill.style.width = "10%";
      cutProgressMsg.textContent = "正在执行原生 3D 剖切与定位销生成…";
      cutProgressPct.textContent = "10%";
      window.orca.postMessage({
        cmd: "apply_cut",
        object_id: targetId,
        normal_scaled: item.normal_scaled,
        offset_scaled: item.offset_scaled,
        post_cut_mode: postCutModeSelect.value,
        auto_arrange: autoArrangeCheck.checked,
        connector_mode: connectorModeSelect.value,
        pin_sites: pins,
        label: "#" + item.rank + " " + item.label
      });
    };
    return div;
  }

  function renderCutResults() {
    if (!state.cutBaseline) return;
    if (state.activeTab === "cut") cutResultSection.style.display = "block";
    cutList.innerHTML = "";
    if (!state.cutCandidates.length) {
      cutSummaryGrid.innerHTML = "";
      cutList.innerHTML = "<div class='cut-tip'>未找到优于原姿态的有效 1 刀切面（模型可能过薄或已接近无支撑）。</div>";
      return;
    }
    var best = state.cutCandidates[0];
    var supPct = best.delta_support_pct || 0;
    cutSummaryGrid.innerHTML =
      "<div class='kpi'><div class='k-val'>" + (supPct <= 0 ? supPct.toFixed(0) : "+" + supPct.toFixed(0)) + "%</div><div class='k-lbl'>预计支撑降幅</div></div>" +
      "<div class='kpi'><div class='k-val'>" + best.cut_area_cm2 + " cm²</div><div class='k-lbl'>新增平底着床</div></div>" +
      "<div class='kpi'><div class='k-val" + (best.tiny_total > 0 ? " warn" : "") + "'>" + best.tiny_total + " 碎件</div><div class='k-lbl'>3D 连通性检查</div></div>";
    for (var i = 0; i < state.cutCandidates.length; i++) {
      cutList.appendChild(makeCutCard(state.cutCandidates[i]));
    }
  }

  function arm() {
    window.orca.onMessage(onHost);
    tabOrient.onclick = function () { switchTab("orient"); };
    tabCut.onclick = function () { switchTab("cut"); };
    document.getElementById("refreshBtn").onclick = function () {
      window.orca.postMessage({ cmd: "refresh" });
    };
    document.getElementById("cutRefreshBtn").onclick = function () {
      window.orca.postMessage({ cmd: "refresh" });
    };
    document.getElementById("goOrientBtn").onclick = function () {
      switchTab("orient");
      window.orca.postMessage({ cmd: "refresh" });
    };
    objSelect.onchange = updateObjMeta;

    applyThreshBtn.onclick = function () {
      window.orca.postMessage({
        cmd: "apply_threshold",
        object_id: state.selectedObjectId,
        angle: state.activeRecDeg || 30,
        critical_only: Boolean(state.activeRecCrit),
        build_plate_only: Boolean(state.activeRecBpo),
        enable_brim: Boolean(state.activeRecBrim)
      });
    };

    var pills = document.querySelectorAll("#strategyPills .pill");
    for (var i = 0; i < pills.length; i++) {
      pills[i].onclick = function () {
        for (var j = 0; j < pills.length; j++) pills[j].classList.remove("active");
        this.classList.add("active");
        state.strategy = this.getAttribute("data-strategy");
      };
    }

    runBtn.onclick = function () {
      var obj = currentObj();
      if (!obj || state.busy) return;
      showErr("");
      sliceBox.style.display = "none";
      setBusy(true);
      progressWrap.style.display = "block";
      progressFill.style.width = "3%";
      progressMsg.textContent = "正在读取模型网格…";
      progressPct.textContent = "3%";
      window.orca.postMessage({
        cmd: "optimize",
        object_id: obj.id,
        strategy: state.strategy,
        precision: precisionSelect.value,
        build_plate_only: bpoCheck.checked,
        critical_regions_mode: critModeCheck.checked
      });
    };

    cancelBtn.onclick = function () {
      window.orca.postMessage({ cmd: "cancel" });
    };

    runCutBtn.onclick = function () {
      var obj = currentObj();
      if (!obj || state.busy) return;
      showErr("");
      cutStatus.style.display = "none";
      setBusy(true);
      cutProgressWrap.style.display = "block";
      cutProgressFill.style.width = "3%";
      cutProgressMsg.textContent = "正在读取模型网格…";
      cutProgressPct.textContent = "3%";
      window.orca.postMessage({
        cmd: "optimize_cut",
        object_id: obj.id,
        precision: cutPrecisionSelect.value
      });
    };

    cancelCutBtn.onclick = function () {
      window.orca.postMessage({ cmd: "cancel" });
    };

    restoreBtn.onclick = function () {
      if (!state.baseline) return;
      state.appliedKey = "base";
      renderResults();
      window.orca.postMessage({ cmd: "restore" });
    };

    sliceBtn.onclick = function () {
      if (!state.selectedObjectId || state.verifyActive) return;
      sliceBtn.disabled = true;
      sliceBtn.textContent = "切片中…";
      sliceBox.style.display = "block";
      sliceBox.textContent = "已触发原生切片，等待支撑与首层/翘边数据生成…";
      window.orca.postMessage({ cmd: "slice_measure", object_id: state.selectedObjectId });
    };

    verifyTop3Btn.onclick = function () {
      if (!state.selectedObjectId || !state.candidates.length || state.verifyActive) return;
      var count = Math.min(3, state.candidates.length);
      state.verifyQueue = [];
      for (var i = 0; i < count; i++) state.verifyQueue.push("cand-" + i);
      state.verifyIdx = -1;
      state.verifyActive = true;
      state.winnerKey = null;
      verifyTop3Btn.disabled = true;
      verifyTop3Btn.textContent = "终审切片中…";
      sliceBtn.disabled = true;
      restoreBtn.disabled = true;
      runNextVerify();
    };

    window.orca.postMessage({ cmd: "ready" });
  }

  function whenOrca(left) {
    if (window.orca) { arm(); return; }
    if (left <= 0) { showErr("插件页面桥接未就绪。"); return; }
    setTimeout(function () { whenOrca(left - 1); }, 50);
  }
  whenOrca(100);
</script>
</body>
</html>
"""


# ---------------------------------------------------------------------------
# Snapmaker Orca Plugin Registration
# ---------------------------------------------------------------------------

if orca is not None:

    class BestOrientDock(orca.script.ScriptPluginCapabilityBase):
        def get_name(self):
            return "最佳打印角度"

        def on_load(self):
            self.open_panel()

        def execute(self):
            self.open_panel()
            return orca.ExecutionResult.success("已打开最佳打印角度面板")

        def open_panel(self):
            global _PANEL
            with _PANEL_LOCK:
                if _PANEL is not None:
                    try:
                        if _PANEL.is_open():
                            _PANEL.show()
                            return
                    except Exception:
                        pass
                _PANEL = orca.host.ui.create_dock_panel(
                    html=HTML,
                    title="最佳打印角度",
                    width=390,
                    height=680,
                    on_message=self.on_message,
                    on_close=self.on_close,
                    dock="right",
                )

        def on_close(self):
            global _PANEL
            _JOB_CANCEL.set()
            with _PANEL_LOCK:
                _PANEL = None

        def on_message(self, message):
            global _JOB_RUNNING
            if not isinstance(message, dict):
                return
            cmd = message.get("cmd")

            if cmd in ("ready", "refresh"):
                try:
                    scene = _read_scene_state()
                    scene["cmd"] = "scene"
                    _post(scene)
                except Exception as exc:
                    _post({"cmd": "error", "text": f"读取盘面失败：{exc}"})
                return

            if cmd == "cancel":
                _JOB_CANCEL.set()
                return

            if cmd == "optimize":
                with _JOB_LOCK:
                    if _JOB_RUNNING:
                        _post({"cmd": "error", "text": "已有优化任务正在运行，请等待完成或先取消。"})
                        return
                    _JOB_RUNNING = True
                    _JOB_CANCEL.clear()
                try:
                    object_id = int(message["object_id"])
                    obj_name, verts, tris, cur_rot = _snapshot_object_mesh(object_id)
                    bundle = orca.host.preset_bundle()
                    bed_x, bed_y, max_z = _parse_bed_size(bundle)
                    layer_h, nozzle_d, filament = _read_process_params(bundle)
                    cfg = OrientConfig(
                        overhang_angle_deg=30.0,
                        strategy=str(message.get("strategy", "balanced")),
                        precision=str(message.get("precision", "standard")),
                        build_plate_only=bool(message.get("build_plate_only", True)),
                        critical_regions_mode=bool(message.get("critical_regions_mode", False)),
                        bed_size_xy=(bed_x, bed_y),
                        max_height_mm=max_z,
                        layer_height_mm=layer_h,
                        nozzle_diameter_mm=nozzle_d,
                        filament_type=filament,
                    )
                except Exception as exc:
                    with _JOB_LOCK:
                        _JOB_RUNNING = False
                    _post({"cmd": "error", "text": f"准备数据失败：{exc}"})
                    return

                threading.Thread(
                    target=_run_optimize_worker,
                    args=(object_id, obj_name, verts, tris, cur_rot, cfg),
                    daemon=True,
                    name="best-orient-worker",
                ).start()
                return

            if cmd == "optimize_cut":
                with _JOB_LOCK:
                    if _JOB_RUNNING:
                        _post({"cmd": "error", "text": "已有优化任务正在运行，请等待完成或先取消。"})
                        return
                    _JOB_RUNNING = True
                    _JOB_CANCEL.clear()
                try:
                    object_id = int(message["object_id"])
                    obj_name, verts, tris, cur_rot = _snapshot_object_mesh(object_id)
                    cfg = CutConfig(
                        overhang_angle_deg=30.0,
                        precision=str(message.get("precision", "standard")),
                    )
                except Exception as exc:
                    with _JOB_LOCK:
                        _JOB_RUNNING = False
                    _post({"cmd": "error", "text": f"准备切件数据失败：{exc}"})
                    return

                threading.Thread(
                    target=_run_cut_worker,
                    args=(object_id, obj_name, verts, tris, cur_rot, cfg),
                    daemon=True,
                    name="auto-cut-worker",
                ).start()
                return

            if cmd == "apply_cut":
                try:
                    if not hasattr(orca.host.ui, "cut_object_by_plane"):
                        raise RuntimeError("当前 Snapmaker Orca 构建版本暂未包含 cut_object_by_plane 接口，请更新构建后重试。")
                    object_id = int(message["object_id"])
                    n_scaled = _normalize(np.asarray(message["normal_scaled"], dtype=np.float64))
                    offset_scaled = float(message["offset_scaled"])
                    post_cut_mode = str(message.get("post_cut_mode", "smart")).lower()
                    auto_arrange = bool(message.get("auto_arrange", True))
                    place_on_cut = True  # Always start from flat-on-cut; post-cut orient compares against it

                    # Read the object's live instance rotation so the cut plane matches the exact mesh even if rotated
                    live_rot = None
                    for obj in orca.host.model().objects():
                        if int(obj.id()) == object_id and obj.instance_count() > 0:
                            live_rot = tuple(float(x) for x in obj.instance(0).rotation())
                            break
                    if live_rot is None:
                        raise RuntimeError("所选对象已不在当前盘面上，请先刷新盘面。")

                    R_live = euler_xyz_to_matrix(*live_rot)
                    n_world = _normalize(R_live @ n_scaled)

                    connector_mode = str(message.get("connector_mode", "dowel")).lower()
                    raw_sites = message.get("pin_sites") or []
                    connectors_arg = None
                    if connector_mode in ("dowel", "plug") and isinstance(raw_sites, list) and len(raw_sites) > 0:
                        conn_list = []
                        for site in raw_sites[:2]:
                            pos_s = np.asarray(site["pos_scaled"], dtype=np.float64)
                            pos_w = R_live @ pos_s
                            conn_list.append(
                                {
                                    "pos": [float(pos_w[0]), float(pos_w[1]), float(pos_w[2])],
                                    "type": connector_mode,
                                    "radius": float(site.get("radius", 3.0)),
                                    "depth": float(site.get("depth", 4.5)),
                                    "radius_tolerance": 0.15,
                                    "height_tolerance": 0.25,
                                }
                            )
                        connectors_arg = conn_list

                    res = orca.host.ui.cut_object_by_plane(
                        object_id,
                        float(n_world[0]),
                        float(n_world[1]),
                        float(n_world[2]),
                        offset_scaled,
                        instance_index=0,
                        place_on_cut=place_on_cut,
                        keep_upper=True,
                        keep_lower=True,
                        take_snapshot=True,
                        connectors=connectors_arg,
                        fit_to_plate=True,
                    )
                    main_ids = [int(x) for x in res.get("main_object_ids", res.get("object_ids", [])[:2])]
                    cut_meta = {
                        "label": str(message.get("label", "")),
                        "created_count": int(res.get("created_count", 0)),
                        "object_ids": list(res.get("object_ids", [])),
                        "object_names": list(res.get("object_names", [])),
                        "connector_count": int(res.get("connector_count", 0)),
                        "all_inside_plate": bool(res.get("all_inside_plate", True)),
                    }

                    if post_cut_mode in ("smart", "auto_orient") and main_ids:
                        with _JOB_LOCK:
                            if _JOB_RUNNING:
                                _post({"cmd": "error", "text": "已有优化任务正在运行，切件已完成但跳过了逐块定向。"})
                                return
                            _JOB_RUNNING = True
                            _JOB_CANCEL.clear()
                        try:
                            pieces: list[dict[str, Any]] = []
                            for idx_p, mid in enumerate(main_ids):
                                p_name, p_verts, p_tris, p_rot = _snapshot_object_mesh(mid)
                                pieces.append(
                                    {
                                        "object_id": mid,
                                        "name": p_name,
                                        "verts": p_verts,
                                        "tris": p_tris,
                                        "cur_rot": p_rot,
                                        "is_lower_b": (idx_p == 1),
                                    }
                                )
                            bundle = orca.host.preset_bundle()
                            bed_x, bed_y, max_z = _parse_bed_size(bundle)
                            layer_h, nozzle_d, filament = _read_process_params(bundle)
                            piece_cfg = OrientConfig(
                                overhang_angle_deg=30.0,
                                strategy="balanced",
                                precision="fast",
                                build_plate_only=True,
                                bed_size_xy=(bed_x, bed_y),
                                max_height_mm=max_z,
                                layer_height_mm=layer_h,
                                nozzle_diameter_mm=nozzle_d,
                                filament_type=filament,
                            )
                        except Exception:
                            with _JOB_LOCK:
                                _JOB_RUNNING = False
                            raise

                        threading.Thread(
                            target=_run_post_cut_orient_worker,
                            args=(pieces, post_cut_mode, connector_mode, auto_arrange, cut_meta, piece_cfg),
                            daemon=True,
                            name="post-cut-orient-worker",
                        ).start()
                        return

                    arranged = False
                    if auto_arrange and hasattr(orca.host.ui, "arrange_plate"):
                        orca.host.ui.arrange_plate()
                        arranged = True
                    _post({"cmd": "cut_applied", **cut_meta, "piece_notes": [], "arranged": arranged})
                    scene = _read_scene_state()
                    scene["cmd"] = "scene"
                    _post(scene)
                except Exception as exc:
                    _post({"cmd": "error", "text": f"执行切件失败：{exc}"})
                return

            if cmd == "finish_cut_pipeline":
                try:
                    actions = message.get("actions") or []
                    for act in actions:
                        oid = int(act["object_id"])
                        rx, ry, rz = [float(x) for x in act["euler_rad"]]
                        orca.host.ui.set_object_orientation(
                            oid, rx, ry, rz, instance_index=0, drop_to_bed=True, take_snapshot=False
                        )
                    arranged = False
                    if bool(message.get("auto_arrange", True)) and hasattr(orca.host.ui, "arrange_plate"):
                        orca.host.ui.arrange_plate()
                        arranged = True
                    cut_meta = message.get("cut_meta") or {}
                    _post(
                        {
                            "cmd": "cut_applied",
                            **cut_meta,
                            "piece_notes": list(message.get("piece_notes") or []),
                            "arranged": arranged,
                        }
                    )
                    scene = _read_scene_state()
                    scene["cmd"] = "scene"
                    _post(scene)
                except Exception as exc:
                    _post({"cmd": "error", "text": f"切后逐块定向/排盘失败：{exc}"})
                return

            if cmd == "apply":
                try:
                    object_id = int(message["object_id"])
                    rx, ry, rz = [float(x) for x in message["euler_rad"]]
                    take_snap = bool(message.get("take_snapshot", True))
                    res = orca.host.ui.set_object_orientation(
                        object_id, rx, ry, rz, instance_index=0, drop_to_bed=True, take_snapshot=take_snap
                    )
                    _post(
                        {
                            "cmd": "applied",
                            "label": str(message.get("label", "")),
                            "size_mm": [round(float(x), 1) for x in res["size_mm"]],
                        }
                    )
                except Exception as exc:
                    _post({"cmd": "error", "text": f"应用旋转失败：{exc}"})
                return

            if cmd == "apply_and_slice":
                try:
                    object_id = int(message["object_id"])
                    rx, ry, rz = [float(x) for x in message["euler_rad"]]
                    orca.host.ui.set_object_orientation(
                        object_id, rx, ry, rz, instance_index=0, drop_to_bed=True, take_snapshot=False
                    )
                    orca.host.ui.lock_object(object_id)
                    orca.host.reslice()
                    _post({
                        "cmd": "slice_status",
                        "polling": True,
                        "attempt": 0,
                        "text": f"正在切片终审 {message.get('label', '')}，等待真实支撑与防炒面指标…",
                    })
                except Exception as exc:
                    _post({"cmd": "error", "text": f"切片终审启动失败：{exc}"})
                return

            if cmd == "apply_threshold":
                try:
                    angle = max(15, min(60, int(round(float(message.get("angle", 30))))))
                    crit_only = bool(message.get("critical_only", False))
                    bpo = message.get("build_plate_only", None)
                    enable_brim = bool(message.get("enable_brim", False))

                    tx = orca.host.preset.process.begin_update()
                    tx.set("support_threshold_angle", str(angle))
                    tx.set("support_critical_regions_only", "1" if crit_only else "0")
                    if bpo is not None:
                        tx.set("support_on_build_plate_only", "1" if bool(bpo) else "0")
                    if enable_brim:
                        tx.set("brim_type", "outer_only")
                        tx.set("brim_width", "8")
                    tx.commit()

                    parts = [
                        f"悬垂阈值={angle}°",
                        "仅关键区域=" + ("开" if crit_only else "关"),
                    ]
                    if bpo is not None:
                        parts.append("仅打印板支撑=" + ("开" if bool(bpo) else "关"))
                    if enable_brim:
                        parts.append("外裙边 Brim=8mm")
                    msg = "已同步稳妥工艺：" + "、".join(parts) + "。"

                    oid = message.get("object_id")
                    if oid is not None:
                        obj_warns = []
                        for obj in orca.host.model().objects():
                            if int(obj.id()) == int(oid):
                                ov = obj.config_value("support_threshold_angle")
                                if ov is not None and abs(float(str(ov).strip()) - angle) >= 1.0:
                                    obj_warns.append(f"悬垂阈值={ov}°")
                                oc = obj.config_value("support_critical_regions_only")
                                if oc is not None and (str(oc).strip() in ("1", "true", "True")) != crit_only:
                                    obj_warns.append("仅关键区域=" + ("开" if str(oc).strip() in ("1", "true", "True") else "关"))
                                break
                        if obj_warns:
                            msg += "（该对象另有单独覆写：" + "、".join(obj_warns) + "，请在左侧「对象」面板同步或清除覆写）"
                    _post({"cmd": "threshold_applied", "angle": angle, "critical_only": crit_only, "message": msg})
                except Exception as exc:
                    _post({"cmd": "error", "text": f"应用工艺参数失败：{exc}"})
                return

            if cmd == "restore":
                try:
                    object_id = _STATE.get("object_id")
                    orig = _STATE.get("original_rotation")
                    if object_id is None or orig is None:
                        return
                    res = orca.host.ui.set_object_orientation(
                        int(object_id), float(orig[0]), float(orig[1]), float(orig[2]),
                        instance_index=0, drop_to_bed=True, take_snapshot=True,
                    )
                    _post(
                        {
                            "cmd": "applied",
                            "label": "已恢复原始姿态",
                            "size_mm": [round(float(x), 1) for x in res["size_mm"]],
                        }
                    )
                except Exception as exc:
                    _post({"cmd": "error", "text": f"恢复原姿态失败：{exc}"})
                return

            if cmd == "slice_measure":
                try:
                    object_id = int(message["object_id"])
                    orca.host.ui.lock_object(object_id)
                    orca.host.reslice()
                    _post({"cmd": "slice_status", "polling": True, "attempt": 0, "text": "已触发原生切片，等待支撑路径生成…"})
                except Exception as exc:
                    _post({"cmd": "error", "text": f"启动切片失败：{exc}"})
                return

            if cmd == "slice_poll":
                try:
                    object_id = int(message["object_id"])
                    attempt = int(message.get("attempt", 1))
                    if attempt > 240:
                        _post({"cmd": "error", "text": "等待切片结果超时，可在切片完成后再次点击实测。"})
                        return
                    st = orca.host.ui.locked_object()
                    if st and not st.get("running", False) and st.get("ready", False) and attempt >= 2:
                        stats = _measure_sliced_support(object_id)
                        if stats is not None:
                            stats["cmd"] = "slice_result"
                            _post(stats)
                            return
                    if st and not st.get("running", False) and not st.get("ready", False) and attempt >= 5:
                        _post({"cmd": "slice_status", "polling": False, "text": "切片已中止或参数已变更，请重新点击「切片实测当前支撑」。"})
                        return
                    status_txt = "原生切片运行中…" if (st and st.get("running", False)) else "等待切片完成…"
                    _post({"cmd": "slice_status", "polling": True, "attempt": attempt, "text": status_txt})
                except Exception as exc:
                    _post({"cmd": "error", "text": f"读取切片支撑失败：{exc}"})
                return

    @orca.plugin
    class BestOrientPack(orca.base):
        def register_capabilities(self):
            orca.register_capability(BestOrientDock)


# ---------------------------------------------------------------------------
# CLI Entrypoint (offline testing & 3MF orientation benchmark)
# ---------------------------------------------------------------------------


def main(argv: list[str] | None = None) -> int:
    import argparse

    parser = argparse.ArgumentParser(description="计算 3MF 模型的最佳打印角度")
    parser.add_argument("input_3mf", help="输入 .3mf 文件路径")
    parser.add_argument("--angle", type=float, default=30.0, help="悬垂阈值角度（默认 30°）")
    parser.add_argument("--strategy", choices=["balanced", "min_support", "min_scar", "fast_print"], default="balanced")
    parser.add_argument("--precision", choices=["fast", "standard", "fine"], default="standard")
    parser.add_argument("--critical-only", action="store_true", help="配合「仅支撑关键区域」模式寻优（优先避开大平顶悬垂）")
    parser.add_argument("--cut", action="store_true", help="运行智能 1 刀切件平面搜索（输出 Top 5 切面方案）")
    parser.add_argument("--out", default="", help="可选：将第 1 名推荐角度写回并导出新 3MF")
    args = parser.parse_args(argv)

    t0 = time.perf_counter()
    verts, tris, cur_euler, meta = load_3mf_first_object(args.input_3mf)
    print(f"Loaded {meta.get('name', args.input_3mf)}: {len(verts):,} verts, {len(tris):,} tris in {time.perf_counter()-t0:.2f}s")
    print(
        f"Current rotation (deg): ({math.degrees(cur_euler[0]):.1f}, "
        f"{math.degrees(cur_euler[1]):.1f}, {math.degrees(cur_euler[2]):.1f})"
    )

    t1 = time.perf_counter()
    prep = MeshPreprocess(verts, tris)

    if args.cut:
        cut_cfg = CutConfig(overhang_angle_deg=args.angle, precision=args.precision)
        cut_opt = AutoCutOptimizer(prep, cur_euler, cut_cfg)
        base_info, top_cuts = cut_opt.run(progress_cb=lambda p, m: print(f"  [{p:3d}%] {m}"))
        print(f"1-Cut search finished in {time.perf_counter()-t1:.2f}s\n")
        print(
            f"[BASE ] uncut | sup={base_info['support_cm3']:6.2f} cm3 | ovh={base_info['overhang_cm2']:6.2f} cm2 | "
            f"bed={base_info['bed_cm2']:5.2f} cm2 | H={base_info['height_mm']:.1f} mm"
        )
        for c in top_cuts:
            d = c.to_dict(base_info["support_mm3"], base_info["overhang_mm2"], base_info["bed_mm2"])
            pins = d["pin_sites"]
            pin_info = f"{len(pins)} pins (r={pins[0]['radius']}x{pins[0]['depth']}mm)" if pins else f"0 pins (max_r={d['pin_radius_mm']:.1f}mm)"
            print(
                f"[CUT #{c.rank}] {c.label:14s} | sup={d['support_cm3']:6.2f} cm3 ({d['delta_support_pct']:+5.1f}%) | "
                f"ovh={d['overhang_cm2']:6.2f} cm2 ({d['delta_overhang_pct']:+5.1f}%) | "
                f"FLAT-BED={d['cut_area_cm2']:5.2f} cm2 | parts={d['comp_a']}+{d['comp_b']} (tiny={d['tiny_total']}) | "
                f"H=({d['height_a_mm']:.0f}+{d['height_b_mm']:.0f}mm) | {pin_info}"
            )
        return 0

    cfg = OrientConfig(
        overhang_angle_deg=args.angle,
        strategy=args.strategy,
        precision=args.precision,
        build_plate_only=bool(meta.get("support_on_build_plate_only", True)),
        critical_regions_mode=bool(args.critical_only),
        max_height_mm=float(meta.get("printable_height", 270.0)),
        layer_height_mm=float(meta.get("layer_height", 0.20)),
        nozzle_diameter_mm=float(meta.get("nozzle_diameter", 0.40)),
        filament_type=str(meta.get("filament_type", "PLA")),
    )
    opt = OrientationOptimizer(prep, cur_euler, cfg)
    baseline, top_list = opt.run(progress_cb=lambda p, m: print(f"  [{p:3d}%] {m}"))
    print(f"Optimization finished in {time.perf_counter()-t1:.2f}s\n")

    def show_row(c: OrientationCandidate):
        d = c.to_dict(baseline)
        tag = "BASE" if c.is_current else f"#{c.rank}"
        ds = "" if c.is_current else f" ({d['delta_support_pct']:+.1f}%)"
        da = "" if c.is_current else f" ({d['delta_overhang_pct']:+.1f}%)"
        print(
            f"[{tag:4s}] {c.label:14s} | sup={d['support_cm3']:6.2f} cm3{ds:9s} | "
            f"ovh={d['overhang_cm2']:6.2f} cm2{da:9s} | flat18={d['flat_steep_cm2']:5.2f} cm2 (max {d['max_flat_patch_mm2']:5.0f} mm2) | "
            f"stab={d['stability_score']:3.0f} | crit={d['critical_only_label']} | deg=({d['euler_deg'][0]:6.1f}, {d['euler_deg'][1]:6.1f}, {d['euler_deg'][2]:6.1f})"
        )

    show_row(baseline)
    for c in top_list:
        show_row(c)
    if top_list:
        b = top_list[0]
        print(f"\nRecommended process for #1:")
        print(f"  - Overhang threshold : {b.recommended_threshold_deg} deg ({b.threshold_reason})")
        print(f"  - Critical regions   : {b.critical_only_label} ({b.critical_only_reason})")

    if args.out and top_list:
        write_oriented_3mf(args.input_3mf, args.out, top_list[0].euler_rad, verts)
        print(f"\nExported oriented 3MF to: {args.out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
