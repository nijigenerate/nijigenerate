#include "native_processor.hpp"

namespace nijigenerate::autorig::deterministic::native_detail {

RigPartMeshProcessor::RigPartMeshProcessor(float spacing, float divisions,
        compat::Slice<float> scales, float expansionLimit) {
    MIN_DISTANCE = spacing;
    MASK_THRESHOLD = 1;
    DIV_PER_PART = divisions;
    LARGE_THRESHOLD = 400;
    LENGTH_THRESHOLD = 100;
    RATIO_THRESHOLD = .2f;
    SHARP_EXPANSION_FACTOR = std::min(.01f, expansionLimit);
    NONSHARP_EXPANSION_FACTOR = std::min(.05f, expansionLimit);
    NONSHARP_CONTRACTION_FACTOR = .05f;
    SCALES = {.5f, 0};
    if (!scales.empty()) SCALES = scales.duplicate();
    // An explicit set of interior rings also covers narrow derivatives of the torso.
    if (SCALES.size()>2) LARGE_THRESHOLD = 0;
}

} // namespace nijigenerate::autorig::deterministic::native_detail
