#pragma once
#include "mesh.hpp"

namespace nicxlive::core::nodes { class Node; }
namespace nicxlive::core { class Texture; }
namespace nijigenerate::core::math::triangle { class Outline; }
namespace nijigenerate::viewport::common::mesh {
struct PreviewOutline {
    std::weak_ptr<nicxlive::core::Texture> texture;
    std::shared_ptr<const core::math::triangle::Outline> mask;
};

// Use the target's alpha in editor coordinates without modifying the source
// mesh, its vertices, or the texture during a preview.
std::shared_ptr<IncMesh> ngAutoTriangulate(const std::shared_ptr<IncMesh>& mesh,
    const std::shared_ptr<nicxlive::core::nodes::Node>& target, PreviewOutline* cache = nullptr);
}
