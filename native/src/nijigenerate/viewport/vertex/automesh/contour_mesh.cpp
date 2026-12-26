#include "contour_mesh.hpp"
#include "contour_triangulation.hpp"
#include "nijigenerate/compat/native_access_fault.hpp"

namespace nijigenerate::viewport::vertex::automesh::sampling {
AutoMeshProcessor::Mesh buildMesh(AutoMeshProcessor::Mesh mesh, Vec2Array vertices, const common::AlphaInput& input,
                                  std::uint8_t threshold, Mirror mirror, bool triangulate, bool coverOutline,
                                  Segments guides, double padding, double spacing) {
    if (vertices.size() < 3) return mesh;
    const auto width = input.w, height = input.h;
    Triangles triangles;
    if (triangulate) {
        const auto data = input.img->data();
        const auto solid = [&](int x, int y) {
            return x >= 0 && y >= 0 && x < width && y < height &&
                   data[(std::size_t(y) * width + x) * 4 + 3] >= threshold;
        };
        const auto active = [&](int x, int y) {
            const int rx = mirror.horizontal ? int(std::round(2. * mirror.x - x)) : x;
            const int ry = mirror.vertical ? int(std::round(2. * mirror.y - y)) : y;
            return solid(x, y) || (mirror.horizontal && solid(rx, y)) || (mirror.vertical && solid(x, ry)) ||
                   (mirror.horizontal && mirror.vertical && solid(rx, ry));
        };
        const Outline outline(
            width, height,
            [&](int x, int y) {
                if (x == 0) core::processing::ngCheckpoint();
                return active(x, y);
            },
            padding);
        if (coverOutline) {
            holeContours(
                outline.boundary,
                [&](int x, int y) { return x >= 0 && y >= 0 && x < width && y < height && active(x, y); },
                [&](const auto& loop) {
                    const Ring hole(loop);
                    const auto chain = hole.sample(std::min(spacing, hole.perimeter() / 6.), true);
                    const auto source = mirror.sourceSide(loop);
                    const auto insert = [&](Point p) {
                        source.emit(p, [&](Point q) { vertices.push_back(Vec2{float(q.x), float(q.y)}); });
                    };
                    traceSegments(guides, chain, source);
                    for (const auto p : chain) insert(p);
                    // For a hole the transparent side is inside the closed ring.
                    const auto inset = std::min(padding, hole.breadth() * .35);
                    for (const auto p : stagger(chain, -inset)) insert(p);
                    for (const auto p : innerRow(chain, inset, active)) insert(p);
                });
        }
        triangulateOutline(vertices, triangles, outline, width, height, mirror, coverOutline, guides);
        if (vertices.size() < 3) return mesh;
    }
    const Vec2 center{float(width / 2), float(height / 2)};
    for (std::size_t i = 0; i < vertices.size(); ++i) {
        const auto p = vertices.at(i);
        vertices.set(i, Vec2{p.x - center.x, p.y - center.y});
    }
    compat::ngRequireObject(mesh)->clear();
    auto result = ::nijigenerate::viewport::common::mesh::IncMesh::create(mesh);
    result->changed = true;
    result->vertices.resize(0);
    result->importVertsAndTris(vertices, triangulate ? triangles : Triangles{});
    result->refresh();
    return result;
}

} // namespace nijigenerate::viewport::vertex::automesh::sampling
