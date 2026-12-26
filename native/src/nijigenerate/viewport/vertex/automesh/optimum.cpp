#include "optimum_detail.hpp"
#include <nijigenerate/core/processing_checkpoint.hpp>
#if defined(NG_DEBUG_AUTOMESH_OPT) || defined(NG_DEBUG_AUTOMESH_OPT_FULL)
#include "optimum_diagnostics.hpp"
#endif
#include "common.hpp"
#include "contour_mesh.hpp"
#include <set>
#include "nijigenerate/compat/numeric.hpp"
#include <nodes/grid_deformer.hpp>
#include <cmath>

namespace nijigenerate::viewport::vertex::automesh::optimum {

OptimumAutoMeshProcessor::Mesh OptimumAutoMeshProcessor::autoMesh(Target target, Mesh mesh, bool mirrorHoriz,
                                                                  float axisHoriz, bool mirrorVert, float axisVert) {
    using namespace detail;
    [[maybe_unused]] const auto owner = weak_from_this().lock();
    if (std::dynamic_pointer_cast<nicxlive::core::nodes::GridDeformer>(target)) return mesh;
    const bool drawable = bool(std::dynamic_pointer_cast<nicxlive::core::nodes::Drawable>(target));
    auto input = common::getAlphaInput(target);
    if (input.w <= 0 || input.h <= 0 || !input.img) return mesh;
    const std::int32_t width = input.w, height = input.h;
    if (mirrorHoriz) axisHoriz += static_cast<float>(width / 2);
    if (mirrorVert) axisVert += static_cast<float>(height / 2);
    auto binary = Plane::channel(input.img, 3).duplicate();
    const auto threshold = static_cast<std::uint8_t>(compat::ngFloatToInt32(MASK_THRESHOLD));
    for (std::size_t y = 0; y < binary.shape()[0]; ++y) {
        core::processing::ngCheckpoint();
        for (std::size_t x = 0; x < binary.shape()[1]; ++x) {
            binary.at(y, x) = binary.at(y, x) < threshold ? 0 : 255;
        }
    }
    const float averageSize = static_cast<float>(static_cast<double>(add(width, height)) / 2.0);
    const float minDistance = maximum(static_cast<float>(maximum(width, height)) / DIV_PER_PART, MIN_DISTANCE);
    Vec2Array vertices;
    sampling::Segments guides;
    double padding = 0.;
    const sampling::Mirror mirror{mirrorHoriz, mirrorVert, axisHoriz, axisVert};
    std::set<std::pair<float, float>> seen;
    Contours regions;
    compat::Slice<core::cv::contours::ContourHierarchy> hierarchy;
    core::cv::contours::findContours(binary, regions, hierarchy, core::cv::contours::RetrievalMode::EXTERNAL,
                                     core::cv::contours::ApproximationMethod::NONE);
#if defined(NG_DEBUG_AUTOMESH_OPT_FULL)
    diagnostics::println("regionContours=%s", diagnostics::contourArgument(regions));
#endif
#if defined(NG_DEBUG_AUTOMESH_OPT)
    diagnostics::println("Region contours=%d, Region hierarchy=%d", regions.size(), hierarchy.size());
#endif
    sampling::PointSet smallRegions(minDistance);
    const auto solid = [&](int x, int y) {
        return x >= 0 && y >= 0 && x < width && y < height && binary.at(y, x) != 0;
    };
    const auto order = sampling::componentOrder(regions);
    for (const auto index : order) {
        core::processing::ngCheckpoint();
        const auto& region = regions[index];
        const sampling::Ring ring(region);
        const auto source = mirror.sourceSide(region);
        const auto insert = [&](sampling::Point point) {
            source.emit(point, [&](sampling::Point p) {
                const Vec2 v{float(p.x), float(p.y)};
                if (seen.emplace(v.x, v.y).second) vertices.push_back(v);
            });
        };
        // A component shorter than three sample intervals cannot supply
        // a full ring at this pitch. Retain its coverage pixels and avoid
        // generating several concentric rings around one antialiased texel.
        if (index != order.front() && ring.perimeter() < 3. * minDistance) {
            if (smallRegions.insert(ring.center())) insert(ring.center());
            continue;
        }
        const auto widths = detail::calculateWidthMap(binary, region);
        auto filtered = stdFilter<[](float value) { return value > 0; }>(widths);
        const auto valid = compat::phobos::ngArray(std::move(filtered));
        const double length = static_cast<double>(valid.size());
        const double averageWidth = length > 0. ? sumWidths(valid) / length : 0.;
        const bool sharp = averageWidth < LARGE_THRESHOLD &&
                           (length < LENGTH_THRESHOLD || (length > 0. && averageWidth / length < RATIO_THRESHOLD));
        const auto boundary = ring.sample(minDistance, drawable);
        const double expansion = averageSize * (sharp ? SHARP_EXPANSION_FACTOR : NONSHARP_EXPANSION_FACTOR);
        if (drawable || !sharp)
            for (const auto p : boundary) insert(p);
        if (drawable) {
            sampling::traceSegments(guides, boundary, source);
            padding = std::max(padding, expansion);
            const auto outer = sampling::stagger(boundary, expansion);
            for (const auto p : outer) insert(p);
        } else {
            for (std::size_t i = 0; i < boundary.size(); ++i) insert(sampling::offset(boundary, i, expansion));
        }
        // A short medial path also occurs on broad panels. If two pitches
        // fit across the shape, use the preset's inner rings to avoid a fan
        // of long triangles converging on one corner of the outline.
        if (sharp && ring.breadth() < 2. * minDistance) {
            if (drawable && ring.breadth() > 2.) {
                const double inset = std::min(minDistance * .35, ring.breadth() * .25);
                for (const auto p : sampling::innerRow(boundary, -inset, solid)) insert(p);
            }
            continue;
        }
        if (drawable) {
            const double inset = sharp ? minDistance * .5 : averageSize * NONSHARP_CONTRACTION_FACTOR;
            if (inset > 0. && ring.breadth() > 2.) {
                const auto inner = sampling::innerRow(boundary, -std::min(inset, ring.breadth() * .5), solid);
                for (const auto p : inner) insert(p);
            }
        } else if (!sharp) {
            for (std::size_t i = 0; i < boundary.size(); ++i)
                insert(sampling::offset(boundary, i, -averageSize * NONSHARP_CONTRACTION_FACTOR));
        }
        const auto centerPoint = ring.center();
        for (const float scale : SCALES) {
            if (scale == 1.f || (sharp && std::abs(scale) > 1.f)) continue;
            if (drawable && scale > 1.f) {
                const auto distance = (scale - 1.) * ring.breadth();
                // Merge an outer scale with the explicit expansion if they
                // would put nearly coincident points on the same normal.
                if (std::abs(distance - expansion) < minDistance * .25) continue;
                padding = std::max(padding, distance);
                for (const auto p : sampling::stagger(boundary, distance)) insert(p);
                continue;
            }
            if (scale == 0.f) {
                insert(centerPoint);
                continue;
            }
            const auto inner = ring.sample(minDistance / std::abs(scale));
            for (const auto p : inner) insert(centerPoint + (p - centerPoint) * scale);
        }
    }
    if (vertices.size() < 3) return mesh;
    auto newMesh = sampling::buildMesh(mesh, vertices, input, threshold, mirror, drawable, true, std::move(guides),
                                       padding, minDistance);
    common::mapImageCenteredMeshToTargetLocal(newMesh, target, input);
    newMesh->refresh();
    return newMesh;
}

} // namespace nijigenerate::viewport::vertex::automesh::optimum
