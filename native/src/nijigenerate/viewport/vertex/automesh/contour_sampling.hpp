#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <iterator>
#include <map>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

namespace nijigenerate::viewport::vertex::automesh::sampling {

struct Point {
    double x, y;
    bool operator==(const Point&) const = default;
};

inline Point operator+(Point a, Point b) {
    return {a.x + b.x, a.y + b.y};
}
inline Point operator-(Point a, Point b) {
    return {a.x - b.x, a.y - b.y};
}
inline Point operator*(Point a, double k) {
    return {a.x * k, a.y * k};
}
inline double length(Point v) {
    return std::hypot(v.x, v.y);
}
inline Point unit(Point v) {
    const auto n = length(v);
    return n > 0. ? v * (1. / n) : Point{};
}

// Prioritize the longest components so small fragments cannot take a
// nearby sampling slot away from a larger outline. Resolve ties by position.
template <class Contours> std::vector<std::size_t> componentOrder(const Contours& regions) {
    std::vector<std::size_t> order;
    std::vector<Point> first(regions.size());
    for (std::size_t i = 0; i < regions.size(); ++i) {
        const auto& region = regions[i];
        if (region.empty()) continue;
        const auto p = std::min_element(region.begin(), region.end(), [](const auto& a, const auto& b) {
            return std::tie(a.y, a.x) < std::tie(b.y, b.x);
        });
        first[i] = {double((*p).x), double((*p).y)};
        order.push_back(i);
    }
    std::sort(order.begin(), order.end(), [&](std::size_t i, std::size_t j) {
        if (regions[i].size() != regions[j].size()) return regions[i].size() > regions[j].size();
        return std::tie(first[i].y, first[i].x) < std::tie(first[j].y, first[j].x);
    });
    return order;
}

// Each component has its own closed, consistently wound curve. Arc lengths
// include the closing edge. The input may repeat its initial pixel.
class Ring {
    std::vector<Point> points;
    std::vector<double> arc;
    Point center_{};
    double doubleArea_ = 0.;

    Point at(double s) const {
        const auto perimeter = arc.back();
        if (s < 0.) s += perimeter;
        if (s >= perimeter) s -= perimeter;
        const auto it = std::upper_bound(arc.begin() + 1, arc.end(), s);
        const auto i = std::size_t(it - arc.begin() - 1);
        if (i >= points.size()) return points.front();
        const auto t = (s - arc[i]) / (arc[i + 1] - arc[i]);
        return points[i] + (points[(i + 1) % points.size()] - points[i]) * t;
    }

    // Measure turns over a physical interval on both sides of the point.
    // A single diagonal pixel step should not become a corner of the mesh.
    std::vector<double> anchors(double spacing) const {
        if (points.size() <= 4) return {arc.begin(), arc.end() - 1};
        const auto perimeter = arc.back();
        const auto reach = std::min(spacing, perimeter / 8.);
        std::vector<std::pair<double, double>> candidates;
        for (std::size_t i = 0; i < points.size(); ++i) {
            const auto u = unit(at(arc[i] - reach) - points[i]);
            const auto v = unit(at(arc[i] + reach) - points[i]);
            const auto turn = 1. + u.x * v.x + u.y * v.y;
            if (turn > .25) candidates.emplace_back(-turn, arc[i]);
        }
        std::sort(candidates.begin(), candidates.end());
        std::set<double> knots;
        for (const auto& candidate : candidates) {
            const auto s = candidate.second;
            if (!knots.empty()) {
                const auto it = knots.lower_bound(s);
                const auto before = it == knots.begin() ? *knots.rbegin() - perimeter : *std::prev(it);
                const auto after = it == knots.end() ? *knots.begin() + perimeter : *it;
                if (std::min(s - before, after - s) < reach * .75) continue;
            }
            knots.insert(s);
        }
        if (knots.empty()) knots.insert(0.);
        return {knots.begin(), knots.end()};
    }

  public:
    template <class Contour> explicit Ring(const Contour& contour) {
        for (const auto& p : contour) {
            const Point q{double(p.x), double(p.y)};
            if (points.empty() || points.back() != q) points.push_back(q);
        }
        if (points.size() > 1 && points.front() == points.back()) points.pop_back();
        if (points.empty()) return;
        double area = 0.;
        for (std::size_t i = 0; i < points.size(); ++i) {
            const auto a = points[i], b = points[(i + 1) % points.size()];
            area += a.x * b.y - b.x * a.y;
        }
        doubleArea_ = std::abs(area);
        if (area < 0.) std::reverse(points.begin(), points.end());
        // Canonicalize the seam before summing lengths. This also makes a
        // cyclic shift of the input produce identical floating-point knots.
        const auto less = [](Point a, Point b) { return std::tie(a.y, a.x) < std::tie(b.y, b.x); };
        const auto first = std::min_element(points.begin(), points.end(), less);
        std::rotate(points.begin(), first, points.end());
        if (area == 0.) {
            // A one-pixel stroke can trace the same pixels in both directions.
            // Give its two sides half a texel of support, including the caps.
            if (points.size() == 1) {
                const auto a = points.front();
                points = {a + Point{-.5, -.5}, a + Point{.5, -.5}, a + Point{.5, .5}, a + Point{-.5, .5}};
            } else {
                // Follow the traced path out and back. Joining only its most
                // distant endpoints would cut across bent strokes.
                std::vector<Point> sides;
                for (std::size_t i = 0; i < points.size(); ++i) {
                    const auto p = points[i];
                    const auto u = unit(p - points[(i + points.size() - 1) % points.size()]);
                    const auto v = unit(points[(i + 1) % points.size()] - p);
                    if (length(u + v) < 1.e-8) {
                        const auto cap = p + u * .5;
                        const Point n{u.y * .5, -u.x * .5};
                        sides.push_back(cap + n);
                        sides.push_back(cap - n);
                    } else if (u != v) {
                        const auto tangent = unit(u + v);
                        sides.push_back(p + Point{tangent.y, -tangent.x} * .5);
                    }
                }
                points = std::move(sides);
            }
        } else {
            // Keep reversals on thin strokes. Only a straight run in the
            // same direction may be represented by its two endpoints.
            std::vector<Point> turns;
            for (std::size_t i = 0; i < points.size(); ++i) {
                const auto u = points[i] - points[(i + points.size() - 1) % points.size()];
                const auto v = points[(i + 1) % points.size()] - points[i];
                if (u.x * v.y != u.y * v.x || u.x * v.x + u.y * v.y <= 0.) turns.push_back(points[i]);
            }
            points = std::move(turns);
        }
        arc.push_back(0.);
        for (std::size_t i = 0; i < points.size(); ++i) {
            const auto a = points[i], b = points[(i + 1) % points.size()];
            const auto d = length(b - a);
            center_ = center_ + (a + b) * (.5 * d);
            arc.push_back(arc.back() + d);
        }
        center_ = center_ * (1. / arc.back());
    }

    Point center() const { return center_; }
    double perimeter() const { return arc.empty() ? 0. : arc.back(); }
    // Twice area divided by perimeter tends to the width of a long strip.
    double breadth() const { return arc.empty() ? 0. : doubleArea_ / arc.back(); }

    std::vector<Point> sample(double spacing, bool fitOutline = false) const {
        if (points.empty()) return {};
        if (!std::isfinite(spacing) || spacing < 1.) spacing = 1.;
        const auto perimeter = arc.back();
        auto knots = anchors(spacing);
        knots.push_back(knots.front() + perimeter);
        std::vector<Point> result;
        // Refine curved chords only on the silhouette. Ignore single-pixel
        // staircase noise and keep the requested pitch on straight sections.
        const auto append = [&](auto&& self, double begin, double end, int depth) -> void {
            const auto a = at(begin);
            if (fitOutline && end - begin > 4. && depth < 8) {
                const auto d = at(end) - a;
                const auto squared = d.x * d.x + d.y * d.y;
                double worst = 1.25 * 1.25, split = begin;
                for (double s = begin + 2.; s <= end - 2.; s += 1.) {
                    const auto v = at(s) - a;
                    const auto t = squared > 0. ? std::clamp((v.x * d.x + v.y * d.y) / squared, 0., 1.) : 0.;
                    const auto e = v - d * t;
                    const auto error = e.x * e.x + e.y * e.y;
                    if (error > worst) {
                        worst = error;
                        split = s;
                    }
                }
                if (split > begin) {
                    self(self, begin, split, depth + 1);
                    self(self, split, end, depth + 1);
                    return;
                }
            }
            result.push_back(a);
        };
        for (std::size_t i = 1; i < knots.size(); ++i) {
            const auto span = knots[i] - knots[i - 1];
            const auto count = std::max(1L, std::lround(span / spacing));
            for (long j = 0; j < count; ++j)
                append(append, knots[i - 1] + span * j / count, knots[i - 1] + span * (j + 1) / count, 0);
        }
        if (result.size() < 3) {
            result.clear();
            for (int i = 0; i < 4; ++i) result.push_back(at(knots.front() + perimeter * i / 4.));
        }
        return result;
    }
};

inline Point offset(const std::vector<Point>& ring, std::size_t i, double distance) {
    const auto a = ring[(i + ring.size() - 1) % ring.size()], p = ring[i], b = ring[(i + 1) % ring.size()];
    // Unit tangents give each side of a corner equal influence even when
    // the two neighboring arcs have different sample counts.
    const auto direction = unit(unit(p - a) + unit(b - p));
    return p + Point{direction.y, -direction.x} * distance;
}

// Compare each new ring with all previously accepted scales without a
// quadratic scan of the editor's mesh vertices.
class PointSet {
    double minimum, cell;
    std::map<std::pair<int, int>, std::vector<Point>> bins;

  public:
    explicit PointSet(double distance) : minimum(distance), cell(std::max(1., distance)) {}

    bool insert(Point p, bool boundary = false) {
        const auto x = int(std::floor(p.x / cell)), y = int(std::floor(p.y / cell));
        for (int i = x - 1; i <= x + 1; ++i)
            for (int j = y - 1; j <= y + 1; ++j) {
                const auto found = bins.find({i, j});
                if (found == bins.end()) continue;
                for (const auto q : found->second) {
                    const auto d = q - p;
                    // Boundary spacing is measured along the curve. A narrow band
                    // may have two opposite sides closer than the interior pitch.
                    if (d.x * d.x + d.y * d.y <= (boundary ? 0. : minimum * minimum)) return false;
                }
            }
        bins[{x, y}].push_back(p);
        return true;
    }
};

inline double side(Point a, Point b, Point p) {
    return (b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x);
}

// Keep only extremal pixels of a missed section, so that a long uncovered
// edge does not add a row of closely spaced vertices to the triangulator.
inline std::vector<Point> supportPoints(std::vector<Point> points) {
    const auto less = [](Point a, Point b) { return std::tie(a.x, a.y) < std::tie(b.x, b.y); };
    std::sort(points.begin(), points.end(), less);
    points.erase(std::unique(points.begin(), points.end()), points.end());
    if (points.size() < 3) return points;
    std::vector<Point> hull;
    const auto append = [&](Point p, std::size_t start) {
        while (hull.size() >= start + 2 && side(hull[hull.size() - 2], hull.back(), p) <= 0.) hull.pop_back();
        hull.push_back(p);
    };
    for (const auto p : points) append(p, 0);
    const auto start = hull.size() - 1;
    for (auto i = points.size() - 1; i > 0; --i) append(points[i - 1], start);
    hull.pop_back();
    return hull;
}

struct Mirror {
    bool horizontal, vertical;
    double x, y;
    bool fromRight = false, fromBottom = false;

    template <class Contour> Mirror sourceSide(const Contour& region) const {
        auto result = *this;
        result.fromRight = horizontal && std::all_of(region.begin(), region.end(), [&](auto p) { return p.x > x; });
        result.fromBottom = vertical && std::all_of(region.begin(), region.end(), [&](auto p) { return p.y > y; });
        return result;
    }

    Point fold(Point p) const {
        return {horizontal ? x - std::abs(p.x - x) : p.x, vertical ? y - std::abs(p.y - y) : p.y};
    }

    template <class Emit> void emit(Point p, Emit&& add) const {
        if (fromRight) p.x = 2. * x - p.x;
        if (fromBottom) p.y = 2. * y - p.y;
        if ((horizontal && p.x > x) || (vertical && p.y > y)) return;
        add(p);
        if (horizontal && p.x < x) add(Point{2. * x - p.x, p.y});
        if (vertical && p.y < y) {
            add(Point{p.x, 2. * y - p.y});
            if (horizontal && p.x < x) add(Point{2. * x - p.x, 2. * y - p.y});
        }
    }

    // Apply the spacing decision to the complete symmetric set. Two
    // counterparts near an axis must not suppress one another.
    template <class Emit> void emitSpaced(Point p, PointSet& placed, bool boundary, Emit&& add) const {
        bool first = true, accepted = false;
        emit(p, [&](Point q) {
            const Point v{float(q.x), float(q.y)};
            if (first) {
                accepted = placed.insert(v, boundary);
                first = false;
                if (accepted) add(v);
            } else if (accepted && placed.insert(v, true)) {
                add(v);
            }
        });
    }
};

}
