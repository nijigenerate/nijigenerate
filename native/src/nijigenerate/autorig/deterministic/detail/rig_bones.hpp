#pragma once
#include "native_stage.hpp"
#include <nijigenerate/commands/depth/detail/bone_math.hpp>
#include <nijigenerate/ext/nodes/exdepthbone_node.hpp>
#include <stdexcept>
#include <string>

namespace nijigenerate::autorig::deterministic::native_detail {

using RigTargets = framework::AutoRigTargetAssociations;

inline const auto& anatomicalSpec(std::string_view endpoint) {
    for (const auto& spec : ext::nodes::standardDepthSlots)
        if (spec.endpoint == endpoint) return spec;
    throw std::invalid_argument("Unknown anatomical endpoint");
}

inline auto rigTargets(const Task& task, const Json& state) {
    auto targets = task->inputEvidence<RigTargets>("rig-targets");
    enforceNative(targets && targets->modelIdentity.view() == std::to_string(uuid(indexNative(state,"rootId"))),
        "Bone targets belong to a different model",__LINE__);
    return targets;
}

inline framework::Text boneTargetId(const RigTargets& targets, std::string_view key) {
    return nativeText({targets.modelIdentity.view(),"/rig/bone/",key});
}

inline void associateBone(RigTargets& targets, const Json& definition,
        const std::shared_ptr<ext::nodes::ExDepthBone>& bone) {
    enforceNative(bool(bone),"Scaffold command did not create a depth bone",__LINE__);
    const auto id = boneTargetId(targets,nativeString(indexNative(definition,"id")).view());
    auto tag = framework::Text("rig/bone/support");
    const auto tip = definition.sourceObjectRef().if_contains("tip_landmark");
    if (tip) {
        const auto endpoint = nativeString(*tip);
        tag = nativeText({"rig/bone/",anatomicalSpec(endpoint.view()).endpoint});
    }
    for (const auto& prior : targets.members)
        enforceNative(prior.targetId != id && prior.node != bone->getUUID() &&
            (!tip || prior.tag != tag),"Ambiguous bone target",__LINE__);
    targets.members.push_back({tag,id,bone->getUUID()});
}

// Both semantic tags and compiled target IDs select from the same evidence.
// Only the selected member's node UUID is used to access the current model.
inline auto rigBone(const std::shared_ptr<ext::nodes::ExDepthRigRoot>& root, const RigTargets& targets,
        std::string_view tag, std::string_view key = {}) {
    enforceNative(root && (!tag.empty() || !key.empty()),"Missing depth rig or target selector",__LINE__);
    const auto id = boneTargetId(targets,key);
    const framework::AutoRigTargetAssociation* match = nullptr;
    for (const auto& member : targets.members) {
        if (!member.tag.view().starts_with("rig/bone/")) continue;
        if (!tag.empty() && member.tag.view() != tag) continue;
        if (!key.empty() && member.targetId != id) continue;
        enforceNative(!match,"Ambiguous depth bone target",__LINE__);
        match = &member;
    }
    enforceNative(bool(match),"Missing depth bone target",__LINE__);
    auto bone = commands::depth::bone::detail::findBoneByUuid(root,match->node);
    enforceNative(bool(bone),"Missing bone in the selected depth rig",__LINE__);
    return bone;
}

} // namespace nijigenerate::autorig::deterministic::native_detail
