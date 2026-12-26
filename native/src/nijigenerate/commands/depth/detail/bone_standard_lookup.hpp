#pragma once

// Copyright 2024 nijigenerate contributors. BSD-2-Clause; see repository LICENSE.
// Included once by the original bone.d production translation unit.
#include <nijigenerate/ext/nodes/exdepthbone_node.hpp>
#include <nijigenerate/compat/retained_string.hpp>
#include "bone_input.hpp"
#include <memory>

namespace nijigenerate::actions::node::detail {
// Existing real platform fault implementation in actions/node.cpp.
[[noreturn]] void failActionObjectReference();
}

namespace nijigenerate::commands::depth::bone {
namespace {

std::shared_ptr<ext::nodes::ExDepthBone> findStandardDepthBone(
        std::shared_ptr<ext::nodes::ExDepthRigRoot> root, compat::RetainedString templateKey) {
    if (!root) actions::node::detail::failActionObjectReference();
    using Slot = ext::nodes::StandardDepthSlot;
    auto slot = Slot::None;
    for (const auto& spec : ext::nodes::standardDepthSlots)
        if (spec.templateKey == templateKey.view()) slot = spec.slot;
    if (slot == Slot::None) return nullptr;
    std::shared_ptr<ext::nodes::ExDepthBone> match;
    for (auto bone : root->depthBones()) {
        if (!bone) actions::node::detail::failActionObjectReference();
        if (bone->standardSlot != slot) continue;
        if (match) detail::failInput("Ambiguous standard depth bone slot", 4283);
        match = bone;
    }
    return match;
}

} // namespace
} // namespace nijigenerate::commands::depth::bone
