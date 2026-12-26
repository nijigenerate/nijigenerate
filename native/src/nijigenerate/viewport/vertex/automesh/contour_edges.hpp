#pragma once

#include "contour_sampling.hpp"
#include <array>
#include <cstdint>
#include <limits>

namespace nijigenerate::viewport::vertex::automesh::sampling {

using Segment = std::pair<Point, Point>;
using Segments = std::vector<Segment>;

// Arc-length samples on a straight run can lose collinearity when stored
// as floats. Compare altitude with the longest side, independent of zoom.
inline bool stableFace(Point a, Point b, Point c) {
    const auto squared = [](Point d) { return d.x * d.x + d.y * d.y; };
    const auto scale = std::max({squared(a - b), squared(b - c), squared(c - a)});
    return std::abs(side(a, b, c)) > 8. * std::numeric_limits<float>::epsilon() * scale;
}

// The component finder fills enclosed voids. Walk exposed pixel sides with
// the solid on the right to obtain the missing, oppositely wound loops.
template <class Pixels, class Solid, class Emit> void holeContours(const Pixels& pixels, Solid solid, Emit emit) {
    constexpr int dx[]{0, 1, 0, -1}, dy[]{-1, 0, 1, 0};
    std::set<std::tuple<int, int, int>> visited;
    for (const auto& pixel : pixels) {
        // Every hole has a left wall. A single starting direction suffices.
        int x = pixel.x, y = pixel.y, side = 1;
        if (solid(x + 1, y) || visited.contains({x, y, side})) continue;
        std::vector<Point> loop;
        double area = 0.;
        do {
            if (!visited.emplace(x, y, side).second) break;
            const Point current{double(x), double(y)};
            if (loop.empty() || loop.back() != current) loop.push_back(current);
            const int forward = (side + 1) % 4;
            const int u = x + dx[forward], v = y + dy[forward];
            if (solid(u + dx[side], v + dy[side])) {
                x = u + dx[side];
                y = v + dy[side];
                side = (side + 3) % 4;
            } else if (solid(u, v)) {
                x = u;
                y = v;
            } else {
                side = forward;
            }
            area += current.x * y - current.y * x;
        } while (x != pixel.x || y != pixel.y || side != 1);
        // Sub-texel pinholes have no room for a separate row of vertices.
        if (area < -8. && x == pixel.x && y == pixel.y && side == 1) emit(loop);
    }
}

// Pair the seam with a staggered row. A triangle then has a base on the
// silhouette and two oblique sides instead of a spoke normal to the outline.
template <class Place> std::vector<Point> stagger(const std::vector<Point>& chain, double distance, Place place) {
    std::vector<Point> result;
    if (distance == 0.) return result;
    for (std::size_t i = 0; i < chain.size(); ++i) {
        const auto p = chain[i], q = chain[(i + 1) % chain.size()];
        const auto u = unit(p - chain[(i + chain.size() - 1) % chain.size()]), v = unit(q - p);
        // Keep a cap on a convex turn. A midpoint alone cuts the corner.
        if ((u.x * v.y - u.y * v.x) * distance > 0. && u.x * v.x + u.y * v.y < .65)
            place(result, p, offset(chain, i, distance));
        const auto mid = (p + q) * .5;
        place(result, mid, mid + Point{v.y, -v.x} * distance);
    }
    return result;
}

inline std::vector<Point> stagger(const std::vector<Point>& chain, double distance) {
    return stagger(chain, distance, [](auto& row, Point, Point p) { row.push_back(p); });
}

// A global inset can cross a narrow strip or enter a hole. Only use the
// first solid interval along this normal, keeping the half-pitch offset.
template <class Solid> std::vector<Point> innerRow(const std::vector<Point>& chain, double distance, Solid solid) {
    return stagger(chain, distance, [&](auto& row, Point start, Point end) {
        const auto delta = end - start;
        const auto steps = std::max(1, int(std::ceil(length(delta))));
        int first = 0, last = 0;
        for (int i = 1; i <= steps; ++i) {
            const auto p = start + delta * (double(i) / steps);
            if (!solid(int(std::floor(p.x + .5)), int(std::floor(p.y + .5)))) {
                if (first || i >= 2) break;
                continue;
            }
            if (!first) first = i;
            last = i;
        }
        if (last == steps)
            row.push_back(end);
        else if (first)
            row.push_back(start + delta * (double((first + last) / 2) / steps));
    });
}

inline void traceSegments(Segments& segments, const std::vector<Point>& chain, Mirror source) {
    for (std::size_t i = 0; i < chain.size(); ++i) {
        auto a = chain[i], b = chain[(i + 1) % chain.size()];
        if (source.fromRight) {
            a.x = 2. * source.x - a.x;
            b.x = 2. * source.x - b.x;
        }
        if (source.fromBottom) {
            a.y = 2. * source.y - a.y;
            b.y = 2. * source.y - b.y;
        }
        if ((source.horizontal && std::max(a.x, b.x) > source.x) || (source.vertical && std::max(a.y, b.y) > source.y))
            continue;
        for (int ix = 0; ix <= int(source.horizontal); ++ix)
            for (int iy = 0; iy <= int(source.vertical); ++iy) {
                const auto reflect = [&](Point p) {
                    return Point{ix ? 2. * source.x - p.x : p.x, iy ? 2. * source.y - p.y : p.y};
                };
                segments.emplace_back(reflect(a), reflect(b));
            }
    }
}

// Recover only noncrossing constraints by rotating a shared diagonal in a
// convex quadrilateral. No points move and the covered area is unchanged.
template <class Faces, class Score>
void alignEdges(const std::vector<Point>& points, Faces& faces, const Segments& segments, Score score) {
    using Index = std::uint32_t;
    using Edge = std::pair<Index, Index>;
    const auto edge = [](Index a, Index b) -> Edge { return {std::min(a, b), std::max(a, b)}; };
    std::map<std::pair<float, float>, Index> ids;
    for (Index i = 0; i < points.size(); ++i) ids.emplace(std::pair{float(points[i].x), float(points[i].y)}, i);
    std::set<Edge> guides;
    for (const auto& [p, q] : segments) {
        const auto a = ids.find({float(p.x), float(p.y)}), b = ids.find({float(q.x), float(q.y)});
        if (a != ids.end() && b != ids.end() && a->second != b->second) guides.insert(edge(a->second, b->second));
    }
    struct Half {
        std::size_t face;
        Index opposite;
    };
    const auto crosses = [&](Index a, Index b, Index c, Index d) {
        const auto split = [&](Index u, Index v, Index s, Index t) {
            const auto x = side(points[u], points[v], points[s]), y = side(points[u], points[v], points[t]);
            return (x > 1.e-5 && y < -1.e-5) || (x < -1.e-5 && y > 1.e-5);
        };
        return split(a, b, c, d) && split(c, d, a, b) && stableFace(points[c], points[d], points[a]) &&
               stableFace(points[c], points[d], points[b]);
    };
    // Disjoint flips per sweep keep adjacency valid until it is rebuilt.
    // Stop when no guide can replace a crossing edge.
    for (int sweep = 0; sweep < 8; ++sweep) {
        bool changed = false;
        std::map<Edge, Half> open;
        std::vector<bool> touched(faces.size());
        for (std::size_t i = 0; i < faces.size(); ++i) {
            const auto f = faces[i];
            const std::array<Index, 3> v{f.x, f.y, f.z};
            for (int j = 0; j < 3; ++j) {
                const auto a = v[j], b = v[(j + 1) % 3], c = v[(j + 2) % 3];
                const auto ab = edge(a, b);
                if (guides.contains(ab)) continue;
                const auto [it, added] = open.emplace(ab, Half{i, c});
                if (added || touched[it->second.face]) continue;
                const auto [other, d] = it->second;
                if (!crosses(a, b, c, d)) continue;
                const bool target = guides.contains(edge(c, d));
                if (!target && score(a, b, c, d) <= 0.) continue;
                // The old triangles share a-b. Orient both replacement faces
                // consistently with the first old triangle.
                faces[i] = {a, d, c};
                faces[other] = {b, c, d};
                touched[i] = touched[other] = true;
                changed = true;
                break;
            }
        }
        if (!changed) break;
    }
}

} // namespace nijigenerate::viewport::vertex::automesh::sampling
