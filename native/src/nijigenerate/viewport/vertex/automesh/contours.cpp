#include "contours.hpp"
#include "contour_mesh.hpp"
#include <nijigenerate/core/processing_checkpoint.hpp>
#include "common.hpp"
#include "nijigenerate/compat/numeric.hpp"
#include "nijigenerate/compat/scope_exit.hpp"
#include "nijigenerate/core/cv/contours.hpp"
#include <math/veca.hpp>
#include <nodes/grid_deformer.hpp>
#include <cmath>
#include <utility>

namespace nijigenerate::viewport::vertex::automesh::contours {
namespace {
using Vec2 = nicxlive::core::math::Vec2;
using Mesh = AutoMeshProcessor::Mesh;
namespace cv = ::nijigenerate::core::cv::contours;

// Read through the threshold without modifying a shared alpha cache.
struct AlphaChannel {
    compat::ContiguousView<std::uint8_t, 3> image;
    std::uint8_t threshold;
    std::array<std::size_t, 2> shape() const { return {image.shape()[0], image.shape()[1]}; }
    std::uint8_t operator()(std::ptrdiff_t y, std::ptrdiff_t x) const {
        const auto offset = (y * image.shape()[1] + x) * image.shape()[2] + 3;
        return image.storage().data()[offset] < threshold ? 0 : 255;
    }
};

Mesh generateContours(ContourAutoMeshProcessor& processor, common::AlphaInput input, Mesh mesh, bool mirrorHoriz,
                      float axisHoriz, bool mirrorVert, float axisVert, bool triangulate) {
    const AlphaChannel binary{input.img->sliced(),
                              static_cast<std::uint8_t>(compat::ngFloatToInt32(processor.maskThreshold))};
    if (binary.image.shape()[2] < 4) return mesh;
    const Vec2 center{float(input.w / 2), float(input.h / 2)};
    cv::Contours foundContours;
    compat::Slice<cv::ContourHierarchy> hierarchy;
    cv::findContours(binary, foundContours, hierarchy, cv::RetrievalMode::EXTERNAL, cv::ApproximationMethod::NONE);
    nicxlive::core::math::Vec2Array vertices;
    sampling::Segments guides;
    double padding = 0.;
    const sampling::Mirror mirror{mirrorHoriz, mirrorVert, center.x + axisHoriz, center.y + axisVert};
    if (processor.MAX_DISTANCE < 0) processor.MAX_DISTANCE = processor.SAMPLING_STEP * 2;
    const auto minimum = std::max(0., double(processor.MIN_DISTANCE));
    const auto spacing = std::max(minimum, double(std::min(processor.MAX_DISTANCE, processor.SAMPLING_STEP)));
    sampling::PointSet placed(minimum);
    const auto solid = [&](int x, int y) {
        return x >= 0 && y >= 0 && x < input.w && y < input.h && binary(y, x) != 0;
    };
    const auto order = sampling::componentOrder(foundContours);
    bool coverOutline = false;
    for (const auto index : order) {
        core::processing::ngCheckpoint();
        const auto& contour = foundContours[index];
        const sampling::Ring ring(contour);
        const auto moment = ring.center();
        const auto source = mirror.sourceSide(contour);
        const auto insert = [&](sampling::Point p, bool boundary = false) {
            source.emitSpaced(p, placed, boundary,
                              [&](sampling::Point v) { vertices.push_back(Vec2{float(v.x), float(v.y)}); });
        };
        const auto seam = ring.sample(spacing, triangulate);
        for (const double scale : processor.SCALES) {
            if (scale == 0.) {
                insert(moment);
                continue;
            }
            if (scale == 1.) {
                const bool boundary = index == order.front() || ring.perimeter() >= 3. * minimum;
                coverOutline = true;
                if (triangulate && boundary) sampling::traceSegments(guides, seam, source);
                for (const auto p : seam) insert(p, boundary);
            } else if (triangulate && scale > 1.) {
                const auto distance = std::max(1., (scale - 1.) * ring.breadth());
                padding = std::max(padding, distance);
                for (const auto p : sampling::stagger(seam, distance)) insert(p, true);
            } else if (triangulate && scale >= .8) {
                // Both support rows are spaced along the contour. Applying
                // the interior pitch across rows can eliminate the whole inset.
                for (const auto p : sampling::innerRow(seam, (scale - 1.) * ring.breadth(), solid)) insert(p, true);
            } else {
                const auto rate =
                    std::min(processor.MAX_DISTANCE / std::abs(scale), processor.SAMPLING_STEP / (scale * scale));
                const auto samples = ring.sample(std::max(rate, minimum / std::abs(scale)));
                for (const auto p : samples) insert(moment + (p - moment) * scale);
            }
        }
    }
    if (vertices.size() < 3) return mesh;
    return sampling::buildMesh(mesh, vertices, input, binary.threshold, mirror, triangulate,
                               coverOutline && triangulate, std::move(guides), padding, spacing);
}
}

ContourAutoMeshProcessor::Mesh ContourAutoMeshProcessor::autoMesh(Target target, Mesh mesh, bool mirrorHoriz,
                                                                  float axisHoriz, bool mirrorVert, float axisVert) {
    [[maybe_unused]] const auto owner = weak_from_this().lock();
    if (std::dynamic_pointer_cast<nicxlive::core::nodes::GridDeformer>(target)) return mesh;
    if (MAX_DISTANCE < 0) MAX_DISTANCE = SAMPLING_STEP * 2;
    auto input = common::getAlphaInput(target);
    if (input.w == 0 || input.h == 0 || !input.img) return mesh;
    const bool drawable = bool(std::dynamic_pointer_cast<nicxlive::core::nodes::Drawable>(target));
    auto result = generateContours(*this, input, mesh, mirrorHoriz, axisHoriz, mirrorVert, axisVert, drawable);
    common::mapImageCenteredMeshToTargetLocal(result, target, input);
    return result;
}

ContourAutoMeshProcessor::Mesh ContourAutoMeshProcessor::autoMesh(NodeSlice targets, Mesh mesh, bool mirrorHoriz,
                                                                  float axisHoriz, bool mirrorVert, float axisVert) {
    [[maybe_unused]] const auto owner = weak_from_this().lock();
    auto provider = GenericProjectionAlphaProvider::createSource(targets);
    Mesh result;
    compat::ngRunWithScopeExit(
        [&] {
            auto input = common::alphaInputFromProviderWithImage(provider);
            if (input.w == 0 || input.h == 0 || !input.img)
                result = mesh;
            else
                result = generateContours(*this, input, mesh, mirrorHoriz, axisHoriz, mirrorVert, axisVert, true);
        },
        [&] { provider->dispose(); });
    return result;
}

} // namespace nijigenerate::viewport::vertex::automesh::contours
