#pragma once
#include "exdepthbone_node.hpp"

namespace nijigenerate::ext::nodes {

// Rest endpoints use rig coordinates. A connected child keeps its fitted
// depth offset and takes the change in length of the parent's local segment.
inline void shiftBoneRestSubtree(const std::shared_ptr<nicxlive::core::nodes::Node>& node,
                                nicxlive::core::math::Vec3 delta) {
    if (auto bone = std::dynamic_pointer_cast<ExDepthBone>(node)) {
        for (auto p : {&bone->restHead, &bone->restTail}) {
            p->x += delta.x;
            p->y += delta.y;
            p->z += delta.z;
        }
    }
    for (const auto& child : node->children)
        if (!child->lockToRoot) shiftBoneRestSubtree(child, delta);
}

inline void setConnectedBoneRest(const std::shared_ptr<ExDepthBone>& bone,
                                 nicxlive::core::math::Vec3 head, nicxlive::core::math::Vec3 tail, float roll) {
    using nicxlive::core::math::Vec3;
    const Vec3 tailDelta{tail.x-bone->restTail.x, tail.y-bone->restTail.y, tail.z-bone->restTail.z};
    const Vec3 headDelta{head.x-bone->restHead.x, head.y-bone->restHead.y, head.z-bone->restHead.z};
    const auto children = bone->children;
    for (auto node : children) {
        auto child = std::dynamic_pointer_cast<ExDepthBone>(node);
        if (!child || child->constraintType.view() != "parentTail" || child->lockToRoot) continue;
        auto& t = child->localTransform.translation;
        t.x += tailDelta.x-headDelta.x;
        t.y += tailDelta.y-headDelta.y;
        t.z += tailDelta.z-headDelta.z;
        shiftBoneRestSubtree(child, tailDelta);
        child->localTransform.update();
        child->transformChanged();
    }
    bone->restHead=head;
    bone->restTail=tail;
    bone->restRoll=roll;
}
}
