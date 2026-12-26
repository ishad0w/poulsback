#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""The colour and depth of the logo's cube, exactly, by two independent routes.

Triangle barycentrics over the C vertices (depth_cube_reference.h) and an
orthographic ray/box intersection must agree at every pixel (tools/render-logo.py).
"""

from fractions import Fraction as F

COLORS = [(1, 0, 0, 1), (0, 1, 0, 1), (0, 0, 1, 1), (1, 1, 0, 1), (1, 0, 1, 1), (0, 1, 1, 1)]


def edge(a, b, p):
    return (b[0] - a[0]) * (p[1] - a[1]) - (b[1] - a[1]) * (p[0] - a[0])


def triangles(vertices, point):
    hits = []
    for ordinal in range(12):
        v = vertices[ordinal * 3 : ordinal * 3 + 3]
        area = edge(v[0], v[1], v[2])
        assert area
        weights = [
            edge(v[1], v[2], point) / area,
            edge(v[2], v[0], point) / area,
            edge(v[0], v[1], point) / area,
        ]
        if min(weights) < 0:
            continue
        assert min(weights) > 0, 'fixture intentionally avoids sample-center edges'
        z = sum(w * p[2] for w, p in zip(weights, v))
        color = tuple(v[0][4:])
        assert all(tuple(p[4:]) == color for p in v)
        hits.append((z, color, ordinal))
    return hits


def ray_box(x, y, width, height):
    # Normalize the viewport to the independent 16-unit ray/box basis.
    u = (F(2 * x + 1, 2) - F(width, 2)) * F(16, width)
    v = (F(2 * y + 1, 2) - F(height, 2)) * F(16, height)
    lower = [-3 - v / 2 - 3 * u / 4, v - 3, -3 - v / 2 + 3 * u / 4]
    upper = [3 - v / 2 - 3 * u / 4, v + 3, 3 - v / 2 + 3 * u / 4]
    lo, hi = max(lower), min(upper)
    if lo >= hi:
        return F(1), (0, 0, 0, 1)
    assert lower.count(lo) == 1
    face = [0, 3, 4][lower.index(lo)]
    return F(1, 2) + lo / 16, COLORS[face]
