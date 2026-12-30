#pragma once
#include <nijigenerate/commands/depth/detail/bone_runtime.hpp>
#include <nijigenerate/core/math/homogeneous.hpp>
#include <nijigenerate/core/math/source_matrix_inverse.hpp>
#include <nijigenerate/ext/nodes/exdepthbone_node.hpp>
#include <param/binding_impl.hpp>
#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <vector>

namespace nijigenerate::autorig::deterministic::native_detail {

// Head grids only carry the pose around the joint. Translate their common origin
// with the physical joint even when the skin excludes parent rotations.
inline void bindHeadOrigin(const std::shared_ptr<ext::nodes::ExDepthRigRoot>& rig,
        const std::shared_ptr<ext::nodes::ExDepthBone>& head,
        const std::shared_ptr<nicxlive::core::nodes::Node>& origin,
        const std::shared_ptr<nicxlive::core::param::Parameter>& parameter) {
    namespace rt = nicxlive::core;
    using Scalar = rt::param::ValueParameterBinding;
    const auto parent = origin->parentPtr();
    if (!parent) throw std::runtime_error("Missing head model parent");
    const auto rigToParent = core::math::source_matrix::inverse(parent->transform().matrix()) *
        rig->transform().matrix();
    const auto joint = [&](unsigned x, unsigned y) {
        const auto pose = commands::depth::bone::detail::buildDepthRigRuntime(rig,parameter,{x,y});
        return core::math::ngTransformHomogeneousPoint(rigToParent,pose.at(head->getUUID())->worldHead);
    };
    const auto neutral = parameter->findClosestKeypoint(parameter->defaults);
    const auto base = joint(neutral.x,neutral.y);
    auto tx = std::dynamic_pointer_cast<Scalar>(parameter->getOrAddBinding(origin,"transform.t.x"));
    auto ty = std::dynamic_pointer_cast<Scalar>(parameter->getOrAddBinding(origin,"transform.t.y"));
    if (!tx || !ty) throw std::runtime_error("Missing head model translation binding");
    for (unsigned x=0; x<parameter->axisPoints[0].size(); ++x) {
        for (unsigned y=0; y<parameter->axisPoints[1].size(); ++y) {
            const auto p = joint(x,y);
            tx->setValue({x,y},p.x-base.x);
            ty->setValue({x,y},p.y-base.y);
        }
    }
    tx->reInterpolate();
    ty->reInterpolate();
}

// The face grids exclude parent transforms. Sample their fitted 3D projections
// at the composed joint pitch, rather than baking just Head's local counterturn.
// This also preserves the painted outline, hair envelope and cheek residuals.
struct HeadPitchSample {
    nicxlive::core::param::Vec2u bodyKey;
    float faceY;
};

inline std::vector<HeadPitchSample> headPitchSamples(
        const std::shared_ptr<ext::nodes::ExDepthRigRoot>& rig,
        const std::shared_ptr<ext::nodes::ExDepthBone>& head,
        const std::shared_ptr<nicxlive::core::param::Parameter>& body,
        const std::shared_ptr<nicxlive::core::param::Parameter>& face) {
    using Scalar = nicxlive::core::param::ValueParameterBinding;
    const auto pitch = std::dynamic_pointer_cast<Scalar>(face->getBinding(head,"transform.r.x"));
    if (!pitch || !body->getBinding(head,"transform.r.x"))
        throw std::runtime_error("Missing Head pitch binding");
    const auto center = face->findClosestKeypoint(face->defaults);
    const auto& axis = face->axisPoints[1];
    const auto sample = [&](float angle) {
        for (unsigned y=1; y<axis.size(); ++y) {
            const auto a = pitch->getValue({center.x,y-1}), b = pitch->getValue({center.x,y});
            if (a == b || angle < std::min(a,b)-1.e-6f || angle > std::max(a,b)+1.e-6f) continue;
            return std::lerp(axis[y-1],axis[y],std::clamp((angle-a)/(b-a),0.f,1.f));
        }
        throw std::runtime_error("Head pitch outside the fitted face range");
    };
    std::vector<HeadPitchSample> result;
    for (unsigned x=0; x<body->axisPoints[0].size(); ++x) {
        for (unsigned y=0; y<body->axisPoints[1].size(); ++y) {
            const auto pose = commands::depth::bone::detail::buildDepthRigRuntime(rig,body,{x,y});
            const auto& matrix = pose.at(head->getUUID())->nodeWorld;
            const auto angle = std::atan2(-matrix[1][2],std::hypot(matrix[0][2],matrix[2][2]));
            result.push_back({{x,y},sample(angle)});
        }
    }
    return result;
}

inline void bindHeadPitchSurface(const std::shared_ptr<nicxlive::core::nodes::Node>& node,
        const std::shared_ptr<nicxlive::core::param::Parameter>& body,
        const std::shared_ptr<nicxlive::core::param::Parameter>& face,
        const std::vector<HeadPitchSample>& samples) {
    using Field = nicxlive::core::param::DeformationParameterBinding;
    const auto source = std::dynamic_pointer_cast<Field>(face->getBinding(node,"deform"));
    const auto target = std::dynamic_pointer_cast<Field>(body->getOrAddBinding(node,"deform"));
    if (!source || !target) throw std::runtime_error("Missing fitted head surface");
    const auto center = face->mapValue(face->defaults);
    for (const auto& sample : samples) {
        nicxlive::core::param::Vec2u left{};
        nicxlive::core::math::Vec2 fraction{};
        face->findOffset({center.x,sample.faceY},left,fraction);
        const auto value = source->interpolate(left,fraction);
        target->setValue(sample.bodyKey,value);
    }
    target->reInterpolate();
}

void stabilizeHeadPitchProjection(const std::shared_ptr<nicxlive::core::param::Parameter>& body,
        const std::vector<std::shared_ptr<nicxlive::core::nodes::Node>>& surfaces);

} // namespace nijigenerate::autorig::deterministic::native_detail
