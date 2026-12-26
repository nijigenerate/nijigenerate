#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace nijigenerate::core::math::triangle {

// The silhouette is a union of intervals on each scanline. Retain a small
// texture sampling margin, without filling holes or joining distant islands.
class Outline {
    struct Run {
        int first, last;
    };
    int margin;
    int width, height;
    std::vector<std::vector<Run>> rows;
    bool present = false;

    bool contains(int y, int x0, int x1) const {
        if (y < -margin || y >= height + margin) return false;
        const auto& row = rows[y + margin];
        auto it = std::lower_bound(row.begin(), row.end(), x0, [](Run r, int x) { return r.last < x; });
        return it != row.end() && it->first <= x0 && x1 <= it->last;
    }

  public:
    struct BoundaryPixel {
        int x, y, dx, dy;
    };
    std::vector<BoundaryPixel> boundary;

    template <class Read>
    Outline(int w, int h, Read read, double padding = 2.)
        : margin(int(std::ceil(std::clamp(padding, 2., double(std::max({w, h, 2})))))), width(w), height(h),
          rows(h + 2 * margin) {
        const auto occupied = [&](int x, int y) { return x >= 0 && x < width && y >= 0 && y < height && read(x, y); };
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width;) {
                if (!read(x, y)) {
                    ++x;
                    continue;
                }
                const int first = x++;
                while (x < width && read(x, y)) ++x;
                for (int i = first; i < x; ++i) {
                    const bool l = i > first, r = i + 1 < x;
                    const bool t = occupied(i, y - 1), b = occupied(i, y + 1);
                    if (!(l && r && t && b)) boundary.push_back({i, y, int(l) - r, int(t) - b});
                }
                present = true;
                // Merge as we expand. Large user-selected margins would
                // otherwise store the same span hundreds of times per row.
                const Run span{first - margin, x - 1 + margin};
                for (int offset = 0; offset <= 2 * margin; ++offset) {
                    auto& row = rows[y + offset];
                    auto it = std::lower_bound(row.begin(), row.end(), span.first,
                                               [](Run r, int start) { return r.last + 1 < start; });
                    if (it == row.end() || it->first > span.last + 1) {
                        row.insert(it, span);
                        continue;
                    }
                    it->first = std::min(it->first, span.first);
                    it->last = std::max(it->last, span.last);
                    auto next = it + 1;
                    while (next != row.end() && next->first <= it->last + 1) {
                        it->last = std::max(it->last, next->last);
                        ++next;
                    }
                    if (next != it + 1) row.erase(it + 1, next);
                }
            }
        }
    }
    bool empty() const { return !present; }
    template <class Point> bool contains(Point p) const {
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || p.x < -margin - .5 || p.x >= width + margin - .5 ||
            p.y < -margin - .5 || p.y >= height + margin - .5)
            return false;
        const int x = int(std::floor(p.x + .5));
        return contains(int(std::floor(p.y + .5)), x, x);
    }

    // Intersect the entire triangle with each half-texel row strip. Checking
    // the centroid alone misses both long thin bridges and enclosed holes.
    template <class Point> bool accepts(Point a, Point b, Point c) const {
        if (!contains(a) || !contains(b) || !contains(c)) return false;
        const std::array<Point, 3> pts{a, b, c};
        const int top = int(std::floor(std::min({a.y, b.y, c.y}) + .5));
        const int bottom = int(std::floor(std::max({a.y, b.y, c.y}) + .5));
        for (int y = top; y <= bottom; ++y) {
            double left = width + margin, right = -margin - 1.;
            for (int i = 0; i < 3; ++i) {
                auto p = pts[i], q = pts[(i + 1) % 3];
                if (p.y > q.y) std::swap(p, q);
                if (q.y < y - .5 || p.y > y + .5) continue;
                const double slope = q.y > p.y ? (double(q.x) - p.x) / (double(q.y) - p.y) : 0.;
                const double u = p.y >= y - .5 ? p.x : p.x + slope * (y - .5 - p.y);
                const double v = q.y <= y + .5 ? q.x : q.x + slope * (y + .5 - q.y);
                left = std::min({left, u, v});
                right = std::max({right, u, v});
            }
            if (!contains(y, int(std::floor(left + .5)), int(std::floor(right + .5)))) return false;
        }
        return true;
    }
};

} // namespace nijigenerate::core::math::triangle
