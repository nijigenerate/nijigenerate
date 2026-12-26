#pragma once

#include "automesh.hpp"
#include "contour_edges.hpp"
#include "common.hpp"
#include <math/veca.hpp>

namespace nijigenerate::viewport::vertex::automesh::sampling {

// Both processors supply vertices in image coordinates. Translate to the
// editor's centered frame only after checking the original outline.
AutoMeshProcessor::Mesh buildMesh(AutoMeshProcessor::Mesh mesh, nicxlive::core::math::Vec2Array vertices,
                                  const common::AlphaInput& input, std::uint8_t threshold, Mirror mirror,
                                  bool triangulate, bool coverOutline, Segments guides, double padding, double spacing);

}
