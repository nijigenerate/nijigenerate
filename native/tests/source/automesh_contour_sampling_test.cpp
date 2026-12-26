#include <nijigenerate/viewport/vertex/automesh/contour_edges.hpp>
#include <nijigenerate/core/math/triangle_outline.hpp>
#include <iostream>

using namespace nijigenerate::viewport::vertex::automesh::sampling;

static bool same(const std::vector<Point>& a, const std::vector<Point>& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (length(a[i] - b[i]) > 1.e-7) return false;
    return true;
}

int main() {
    // A V-shaped hem including a repeated closing point and a split top edge.
    std::vector<Point> hem{{0, 0}, {60, 0}, {120, 0}, {120, 80}, {90, 100}, {60, 80}, {30, 100}, {0, 80}, {0, 0}};
    const auto original = Ring(hem).sample(10.);
    if (original.size() < 35 || original.front() == original.back()) return 1;
    for (const auto& p : hem) {
        if (p == Point{60, 0}) continue;
        if (std::find(original.begin(), original.end(), p) == original.end()) return 2;
    }
    hem.pop_back();
    for (std::size_t i = 0; i < hem.size(); ++i) {
        std::rotate(hem.begin(), hem.begin() + 1, hem.end());
        if (!same(original, Ring(hem).sample(10.))) return 3;
        std::reverse(hem.begin(), hem.end());
        if (!same(original, Ring(hem).sample(10.))) return 4;
        std::reverse(hem.begin(), hem.end());
    }
    for (std::size_t i = 0; i < original.size(); ++i) {
        const auto a = original[i], b = original[(i + 1) % original.size()];
        if (length(b - a) > 12. || length(b - a) < 7.) return 5;
        const auto reflected = Point{120. - a.x, a.y};
        if (std::none_of(original.begin(), original.end(), [&](Point p) { return length(p - reflected) < 1.e-7; }))
            return 6;
        if (a.y == 0. && a.x > 10. && a.x < 110. && offset(original, i, 2.).y != -2.) return 7;
    }
    // A short end must not collapse a long thin strip into a single line.
    const std::vector<Point> strip{{10, 10}, {230, 10}, {230, 13}, {10, 13}};
    const auto edge = Ring(strip).sample(20.);
    if (edge.size() != 24) return 8;
    for (const auto p : strip)
        if (std::find(edge.begin(), edge.end(), p) == edge.end()) return 9;
    const std::vector<Point> dot{{13, 14}};
    if (Ring(dot).sample(20.).size() != 4 || !Ring(std::vector<Point>{}).sample(1.).empty()) return 10;
    std::vector<std::vector<Point>> regions{strip, {}, hem, dot};
    if (componentOrder(regions) != std::vector<std::size_t>{2, 0, 3}) return 11;
    if (Ring(strip).center() != Point{120., 11.5}) return 12;
    std::vector<Point> mirrored;
    Mirror{true, true, 2., 5.}.emit({1., 4.}, [&](Point p) { mirrored.push_back(p); });
    if (mirrored != std::vector<Point>{{1., 4.}, {3., 4.}, {1., 6.}, {3., 6.}}) return 13;
    PointSet placed(2.);
    if (!placed.insert({-1., 0.}) || placed.insert({1., 0.}) || !placed.insert({1.01, 0.})) return 14;
    if (!placed.insert({1., 0.}, true) || placed.insert({1., 0.}, true)) return 15;
    const auto hull = supportPoints({{4, 2}, {4, 4}, {4, 3}, {4, 2}, {2, 2}, {3, 3}, {2, 4}});
    if (hull != std::vector<Point>{{2, 2}, {4, 2}, {4, 4}, {2, 4}}) return 16;
    const auto line = supportPoints({{7, 10}, {8, 10}, {7, 10}, {9, 10}, {6, 10}});
    if (line != std::vector<Point>{{6, 10}, {9, 10}}) return 17;
    if (!supportPoints({}).empty() || supportPoints(dot) != dot) return 18;
    const std::vector<Point> stroke{{0, 0}, {20, 20}, {40, 0}, {20, 20}, {0, 0}};
    const auto bent = Ring(stroke).sample(6.);
    if (std::none_of(bent.begin(), bent.end(), [](Point p) { return p.y >= 19.; })) return 19;
    std::vector<Point> oval;
    for (int i = 0; i < 96; ++i) {
        const auto t = 2. * std::acos(-1.) * i / 96.;
        oval.push_back({34. * std::cos(t), 18. * std::sin(t)});
    }
    const auto samples = Ring(oval).sample(8.);
    std::rotate(oval.begin(), oval.begin() + 10, oval.end());
    std::reverse(oval.begin(), oval.end());
    if (samples.size() < 16 || !same(samples, Ring(oval).sample(8.))) return 20;
    const auto offAxis = Mirror{true, true, 0., 0.}.sourceSide(dot);
    mirrored.clear();
    offAxis.emit(dot.front(), [&](Point p) { mirrored.push_back(p); });
    if (mirrored.size() != 4 || mirrored.back() != dot.front()) return 21;
    if (Ring(strip).breadth() >= 3. || Ring(hem).breadth() < 20.) return 22;
    PointSet closeToAxis(8.);
    mirrored.clear();
    const Mirror axes{true, true, 0., 0.};
    for (const auto p : {Point{-1., -2.}, Point{-2., -3.}})
        axes.emitSpaced(p, closeToAxis, false, [&](Point q) { mirrored.push_back(q); });
    if (mirrored != std::vector<Point>{{-1., -2.}, {1., -2.}, {-1., 2.}, {1., 2.}}) return 23;
    using nijigenerate::core::math::triangle::Outline;
    const Outline islands(90, 60, [](int x, int) { return x <= 20 || x >= 60; });
    if (islands.accepts(Point{0, 1}, Point{5, 4}, Point{65, 2})) return 24;
    if (!islands.accepts(Point{0, 1}, Point{5, 4}, Point{22, 2})) return 25;
    const Outline cutout(80, 80, [](int x, int y) { return y < 32 || x < 24 || x > 54; });
    // The centroid is inside, while the lower edge crosses the cutout.
    if (cutout.accepts(Point{3, 36}, Point{75, 36}, Point{39, 3})) return 26;
    const Outline hole(100, 100, [](int x, int y) { return x < 30 || x > 43 || y < 25 || y > 38; });
    // All three edges are inside, but the face would completely hide a hole.
    if (hole.accepts(Point{1, 1}, Point{98, 1}, Point{1, 98})) return 27;
    if (!hole.accepts(Point{4, 3}, Point{4, 65}, Point{26, 10})) return 28;
    if (!Outline(10, 10, [](int, int) { return false; }).empty()) return 29;
    // Retain exterior vertices between successive seam points. The middle
    // of a straight run should have no spoke perpendicular to the boundary.
    const std::vector<Point> seam{{0, 0}, {10, 0}, {20, 0}, {20, 10}, {0, 10}};
    const auto outer = stagger(seam, 2.);
    const auto has = [&](Point p) { return std::find(outer.begin(), outer.end(), p) != outer.end(); };
    if (!has({5, -2}) || !has({15, -2}) || has({10, -2})) return 30;
    if (!same(Ring(strip).sample(20., true), edge)) return 31;
    if (Ring(oval).sample(36., true).size() <= Ring(oval).sample(36.).size()) return 32;
    struct Face {
        std::uint32_t x, y, z;
    };
    const std::vector<Point> quad{{0, 0}, {10, 0}, {5, -2}, {5, 4}};
    std::vector<Face> faces{{2, 3, 0}, {3, 2, 1}};
    const Segments guides{{quad[0], quad[1]}};
    const auto neutral = [](auto...) { return 0.; };
    alignEdges(quad, faces, guides, neutral);
    const auto along = [](Face f) { return (f.x == 0 || f.y == 0 || f.z == 0) && (f.x == 1 || f.y == 1 || f.z == 1); };
    for (auto f : faces) {
        if (!along(f) || side(quad[f.x], quad[f.y], quad[f.z]) <= 0.) return 33;
    }
    alignEdges(quad, faces, guides, [](auto...) { return 1.; });
    if (!along(faces[0]) || !along(faces[1])) return 34;
    auto concave = quad;
    concave[2] = {5, 1};
    faces = {{2, 3, 0}, {3, 2, 1}};
    alignEdges(concave, faces, guides, neutral);
    if (along(faces[0]) || along(faces[1])) return 35;
    const Outline padded(40, 30, [](int x, int y) { return x >= 10 && y >= 10; }, 6.);
    if (!padded.contains(Point{5, 4}) || padded.contains(Point{5, 3})) return 36;
    const auto solid = [](int x, int y) {
        return x >= 0 && y >= 0 && x < 40 && y < 40 && (x < 10 || x > 20 || y < 15 || y > 30);
    };
    const Outline belt(40, 40, solid);
    std::vector<std::vector<Point>> voids;
    holeContours(belt.boundary, solid, [&](const auto& loop) { voids.push_back(loop); });
    if (voids.size() != 1 || length(Ring(voids[0]).center() - Point{15., 22.5}) > 1.e-7) return 37;
    if (stableFace({0, 0}, {16, 8}, {8, 4.000001}) || !stableFace({0, 0}, {16, 8}, {8, 4.1})) return 38;
    // Preserve both rows even if the minimum interior spacing is larger
    // than the distance between the two support rows.
    PointSet dense(16.);
    for (auto p : seam) dense.insert(p, true);
    for (auto p : outer) dense.insert(p, true);
    const auto inner = innerRow(seam, -2., [](int, int) { return true; });
    for (auto p : inner)
        if (!dense.insert(p, true)) return 39;
    if (inner.size() != seam.size() || inner.front() != Point{5, 2}) return 40;
    const auto clipped = innerRow(seam, -9., [](int, int y) { return y <= 3 || y >= 7; });
    if (clipped.empty() || clipped.front() != Point{5, 2}) return 41;
    std::cout << "AutoMesh contour checks passed\n";
}
