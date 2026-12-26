#pragma once
#include "contour_edges.hpp"
#include <nijigenerate/core/math/triangulate.hpp>
#include <nijigenerate/core/math/triangle_outline.hpp>
#include <nijigenerate/core/processing_checkpoint.hpp>
#include <algorithm>
#include <vector>

namespace nijigenerate::viewport::vertex::automesh::sampling {
using core::math::triangle::Outline;
using nicxlive::core::math::Vec2;
using nicxlive::core::math::Vec2Array;
using nicxlive::core::math::Vec4;
using Triangles = compat::Slice<compat::Vec3u>;

struct Sample {
    Point position, normal;
    bool covered = false;
};

inline void markCovered(std::vector<Sample>& pixels, const Vec2Array& vertices, const Triangles& triangles) {
    for (auto& p : pixels) p.covered = false;
    const auto point = [&](std::size_t index) {
        const auto p = vertices.at(index);
        return Point{p.x, p.y};
    };
    for (const auto face : triangles) {
        core::processing::ngCheckpoint();
        const auto a = point(face.x), b = point(face.y), c = point(face.z);
        const auto area = side(a, b, c);
        if (area == 0.) continue;
        const auto low = std::min({a.y, b.y, c.y}), high = std::max({a.y, b.y, c.y});
        auto it = std::lower_bound(pixels.begin(), pixels.end(), low,
                                   [](const Sample& s, double y) { return s.position.y < y; });
        for (; it != pixels.end() && it->position.y <= high; ++it) {
            if (it->covered) continue;
            const auto p = it->position;
            it->covered = side(a, b, p) * area >= 0. && side(b, c, p) * area >= 0. && side(c, a, p) * area >= 0.;
        }
    }
}

// The editor remaps source identities separately when building its preview.
inline void compact(Vec2Array& vertices, Triangles& triangles) {
    std::vector<std::uint32_t> map(vertices.size());
    for (const auto t : triangles) map[t.x] = map[t.y] = map[t.z] = 1;
    Vec2Array used;
    for (std::size_t i = 0; i < map.size(); ++i) {
        if (!map[i]) continue;
        map[i] = static_cast<std::uint32_t>(used.size());
        used.push_back(vertices.at(i));
    }
    for (auto& t : triangles) t = {map[t.x], map[t.y], map[t.z]};
    vertices = std::move(used);
}

// An editor preview may start from a saved mesh without the sampling order.
// Rank both diagonals by how far they follow the actual alpha boundary.
inline double tangentSupport(const Outline& mask, Point a, Point b) {
    const auto d = b - a;
    const auto span = length(d);
    if (span < 2.) return 0.;
    const auto count = std::max(3, int(std::ceil(span)));
    const auto step = d * (1. / count);
    const auto tangent = d * (1. / span);
    double support = 0.;
    for (int i = 0; i < count; ++i) {
        const auto p = a + step * (i + .5);
        double best = 0.;
        // Search a local window, even on long horizontal runs.
        for (int row = 0; row < 4; ++row) {
            const double y = std::ceil(p.y - 1.5) + row;
            if (y > p.y + 1.5) break;
            const auto first = std::lower_bound(
                mask.boundary.begin(), mask.boundary.end(), p.x - 1.5,
                [y](const auto& pixel, double x) { return pixel.y < y || (pixel.y == y && pixel.x < x); });
            for (auto it = first; it != mask.boundary.end() && it->y == y && it->x <= p.x + 1.5; ++it) {
                const double dx = it->x - p.x, dy = it->y - p.y;
                const auto r2 = dx * dx + dy * dy;
                if (r2 > 2.25) continue;
                const auto n = unit({double(it->dx), double(it->dy)});
                const auto alignment = std::abs(n.x * tangent.y - n.y * tangent.x);
                best = std::max(best, alignment / (1. + r2));
            }
        }
        if (best == 0.) return 0.;
        support += best;
    }
    return support / count > .55 ? support / count * span : 0.;
}

// Without image data, continuity in the existing edge graph is the only
// indication that a diagonal belongs to an authored contour.
template <class Chain>
void alignToOutline(const Vec2Array& vertices, Triangles& faces, const Outline* outline, const Segments& guides,
                    Vec2 origin, Chain continues) {
    std::vector<Point> points;
    for (const auto v : vertices.toArray()) points.push_back({v.x + origin.x, v.y + origin.y});
    std::map<std::pair<unsigned, unsigned>, double> cache;
    const auto affinity = [&](unsigned a, unsigned b) {
        const auto key = std::minmax(a, b);
        const auto [it, added] = cache.try_emplace(key, 0.);
        if (added) {
            const auto support = outline ? tangentSupport(*outline, points[a], points[b]) : 0.;
            it->second = support + (continues(a, b) ? 1. : 0.);
        }
        return it->second;
    };
    alignEdges(points, faces, guides, [&](unsigned a, unsigned b, unsigned c, unsigned d) {
        if (affinity(c, d) <= 0.) return 0.;
        return affinity(c, d) - affinity(a, b);
    });
    std::size_t count = 0;
    for (const auto t : faces)
        if (stableFace(points[t.x], points[t.y], points[t.z])) faces[count++] = t;
    faces.resize(count);
}

inline void triangulateOutline(Vec2Array& vertices, Triangles& triangles, const Outline& outline, int width, int height,
                               Mirror mirror, bool coverOutline, const Segments& guides) {
    const Vec4 bounds{0, 0, float(width), float(height)};
    std::vector<Sample> pixels;
    if (coverOutline) {
        pixels.reserve(outline.boundary.size());
        for (auto p : outline.boundary)
            pixels.push_back({{double(p.x), double(p.y)}, unit({double(p.dx), double(p.dy)})});
    }
    std::set<std::pair<float, float>> seen;
    Vec2Array seeds;
    for (const auto p : vertices.toArray()) {
        const bool unique = seen.emplace(p.x, p.y).second;
        if (outline.contains(p) && unique) seeds.push_back(p);
    }
    vertices = std::move(seeds);
    const double pitch = std::clamp(std::max(width, height) / 24., 4., 32.);
    const auto add = [&](Point p) {
        mirror.emit(mirror.fold(p), [&](Point q) {
            const Vec2 v{float(q.x), float(q.y)};
            if (outline.contains(v) && seen.emplace(v.x, v.y).second) vertices.push_back(v);
        });
    };
    for (int pass = 0;; ++pass) {
        core::processing::ngCheckpoint();
        triangles = {};
        if (vertices.size() >= 3) {
            auto [points, faces] = core::math::triangle::triangulate(compat::Slice<Vec2>(vertices.toArray()), bounds);
            vertices = std::move(points);
            alignToOutline(vertices, faces, &outline, guides, {}, [](unsigned, unsigned) { return false; });
            for (const auto t : faces) {
                if (outline.accepts(vertices.at(t.x), vertices.at(t.y), vertices.at(t.z))) triangles.append(t);
            }
        }
        if (!coverOutline || pass == 5) break;
        markCovered(pixels, vertices, triangles);
        // Refine exposed arcs progressively. A single coarse chord on
        // a long outline should not trigger pixel-density tessellation.
        PointSet selected(pass < 3 ? pitch / (1 << pass) : 0.);
        bool missing = false;
        for (const auto& pixel : pixels) {
            if (pixel.covered) continue;
            missing = true;
            const auto p = pixel.position;
            if (!selected.insert(p)) continue;
            if (pass < 3)
                add(p + pixel.normal);
            else if (pass == 3)
                add(p);
            else {
                add(p + Point{-1., .5});
                add(p + Point{1., .5});
                add(p + Point{0., -1.});
            }
        }
        if (!missing) break;
    }
    compact(vertices, triangles);
}
} // namespace nijigenerate::viewport::vertex::automesh::sampling
