#include "detail/bone_runtime.hpp"
#include "detail/bone_fit.hpp"
#include "detail/bone_input.hpp"
#include "detail/bone_action_scope.hpp"
#include "detail/bone_vector_math.hpp"
#include <nijigenerate/compat/native_access_fault.hpp>
#include <nijigenerate/core/math/source_matrix_inverse.hpp>
#include <nijigenerate/ext/nodes/exdepthmapped.hpp>
#include <param/binding_impl.hpp>
#include <puppet.hpp>
#include <algorithm>

namespace nijigenerate::commands::depth::bone::detail {
using nicxlive::core::math::Vec3;
using nicxlive::core::math::Mat4;
using nicxlive::core::common::NullableString;

using nicxlive::core::math::Transform;
using nicxlive::core::nodes::Node;

compat::Slice<float> snapshotTargetDepths(std::shared_ptr<nicxlive::core::nodes::Deformable> target) {
    compat::Slice<float> result;
    if (!target) return result;
    result.resize(target->getVertices().size(), std::numeric_limits<float>::quiet_NaN());
    auto mapped = std::dynamic_pointer_cast<ext::nodes::DepthMappedNode>(target);
    if (!mapped) return result;
    auto stored = mapped->copyDepths();
    const auto count = std::min(result.size(), stored.size());
    if (count > 0) std::copy_n(stored.begin(), count, result.begin());
    return result;
}

float parameterValue(std::shared_ptr<nicxlive::core::nodes::Node> node,
        std::shared_ptr<nicxlive::core::param::Parameter> parameter, compat::Vec2u cursor,
        NullableString key, float fallback) {
    if (!node || !parameter) return fallback;
    auto binding = std::dynamic_pointer_cast<nicxlive::core::param::ValueParameterBinding>(
        parameter->getBinding(node, key));
    if (binding) return binding->getValue({cursor.x, cursor.y});
    return fallback;
}

RuntimeDepthBoneMap buildDepthRigRuntime(std::shared_ptr<ext::nodes::ExDepthRigRoot> root,
        std::shared_ptr<nicxlive::core::param::Parameter> parameter, compat::Vec2u cursor, const ext::nodes::ExDepthBone* materialParent) {
    if (!root) failInput("Depth rig root is required", 1009);
    RuntimeDepthBoneMap runtime;
    // A sampled key replaces the live offsets. Both paths use Node's TRS
    // operation, with rotations expressed in the node's own coordinate frame.
    const auto localPose = [&](const std::shared_ptr<Node>& node) {
        if (!parameter) return node->localTransform.calcOffset(node->offsetTransform);
        const auto key = [&](NullableString name, float fallback = 0.0f) {
            return parameterValue(node, parameter, cursor, name, fallback);
        };
        Transform offset;
        offset.translation = {key(NullableString::fromStaticLiteral("transform.t.x")),
            key(NullableString::fromStaticLiteral("transform.t.y")),
            key(NullableString::fromStaticLiteral("transform.t.z"))};
        offset.rotation = {key(NullableString::fromStaticLiteral("transform.r.x")),
            key(NullableString::fromStaticLiteral("transform.r.y")),
            key(NullableString::fromStaticLiteral("transform.r.z"))};
        offset.scale = {key(NullableString::fromStaticLiteral("transform.s.x"), 1.0f),
            key(NullableString::fromStaticLiteral("transform.s.y"), 1.0f)};
        return node->localTransform.calcOffset(offset);
    };
    const auto lockedParent = [&] {
        auto puppet = root->puppetRef();
        const auto base = puppet && puppet->root ? puppet->root->localTransform.matrix() : Mat4::identity();
        return core::math::source_matrix::inverse(root->transform().matrix()) * base;
    };

    // depthBones() visits parents first. Rest positions are in rig space,
    // so undo their translation once, without reorienting the rotation axes
    // along a guessed child or terminal direction.
    for (auto bone : root->depthBones()) {
        auto rb = sourceDepthBoneObject<RuntimeDepthBone>();
        rb->source = bone;
        effectiveDepthBoneRest(root, bone, rb->restHead, rb->restTail);
        rb->restLength = std::max(segmentLength(rb->restHead, rb->restTail), 1e-4f);
        const auto h = rb->restHead;
        const auto inverseBind = Mat4::translation({-h.x, -h.y, -h.z});
        auto nodeParent = Mat4::identity();
        auto targetParent = Mat4::identity();
        // The GPU uses the physical parent to measure terminal weights even
        // when lockToRoot removes that parent's transform from the chain.
        if (auto parentNode = bone->parentRef()) {
            if (auto parent = runtime.find(parentNode->getUUID())) rb->parent = *parent;
        }
        auto cursorNode = std::static_pointer_cast<Node>(bone);
        while (cursorNode && cursorNode != root) {
            if (cursorNode->lockToRootValue()) {
                nodeParent = lockedParent() * nodeParent;
                targetParent = nodeParent;
                break;
            }
            cursorNode = cursorNode->parentRef();
            if (!cursorNode || cursorNode == root) break;
            if (auto parent = runtime.find(cursorNode->getUUID())) {
                targetParent = (*parent)->targetWorld * nodeParent;
                nodeParent = (*parent)->nodeWorld * nodeParent;
                break;
            }
            nodeParent = localPose(cursorNode).matrix() * nodeParent;
            targetParent = nodeParent;
        }
        auto local = localPose(bone);
        rb->nodeWorld = nodeParent * local.matrix();
        rb->worldHead = transformPoint(rb->nodeWorld, {0, 0, 0});
        rb->worldTail = transformPoint(rb->nodeWorld,
            {rb->restTail.x - h.x, rb->restTail.y - h.y, rb->restTail.z - h.z});

        // Inheritance and channel masks affect only the drawing. The Node
        // origin still follows the scene hierarchy, including at a locked foot.
        const auto t = bone->localTransform.translation;
        if (!bone->allowParentToTargets && !bone->lockToRootValue())
            targetParent = Mat4::translation({h.x - t.x, h.y - t.y, h.z - t.z});
        if (bone->lockTranslation) local.translation = t;
        if (bone->lockRotation) local.rotation = {0, 0, 0};
        if (bone->lockTranslation || bone->lockRotation) local.update();
        if (bone.get() == materialParent) {
            // The scene already applies this transform to the drawing.
            rb->targetWorld = Mat4::translation(h);
            rb->skinMatrix = Mat4::identity();
        } else {
            rb->targetWorld = targetParent * local.matrix();
            rb->skinMatrix = rb->targetWorld * inverseBind;
            rb->poseYaw = local.rotation.y;
        }
        rb->noYawSkinMatrix = rb->skinMatrix;
        if (rb->poseYaw != 0.0f) {
            local.rotation.y = 0.0f;
            local.update();
            rb->noYawSkinMatrix = targetParent * local.matrix() * inverseBind;
        }
        runtime.set(bone->getUUID(), rb);
    }
    return runtime;
}

Mat4 depthBoneNoYawSkinMatrix(std::shared_ptr<RuntimeDepthBone> bone) {
    return bone ? bone->noYawSkinMatrix : Mat4::identity();
}

void appendVec3(compat::Slice<float>& values, Vec3 value) {
    values.append(value.x);
    values.append(value.y);
    values.append(value.z);
}

void appendMat4(compat::Slice<float>& values, Mat4 value) {
    for (int i = 0; i < 16; ++i) values.append(value[i / 4][i % 4]);
}

} // namespace nijigenerate::commands::depth::bone::detail
