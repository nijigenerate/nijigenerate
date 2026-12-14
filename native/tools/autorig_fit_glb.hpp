#pragma once

#include <nijigenerate/autorig/fit3d/fit.hpp>

namespace nijigenerate::autorig::fit3d::tool {
FaceMesh readAdjustedHead(std::span<const std::uint8_t> bytes);
Bytes writeFitGlb(const FittedBody& body);
}
