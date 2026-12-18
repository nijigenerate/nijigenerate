#pragma once

#include <math/camera.hpp>
#include <runtime_state.hpp>

namespace nijigenerate::viewport::base {

// The editor thread owns both the render target and its pixel-to-world mapping.
// Panning the presentation of a frozen target does not change either one.
struct RenderedFrame {
    nicxlive::core::math::Mat4 worldToClip;
    int width = 0, height = 0;

    void record(const nicxlive::core::math::Mat4& matrix) {
        worldToClip = matrix;
        nicxlive::core::inGetViewport(width, height);
    }
};
inline RenderedFrame renderedFrame;

}
