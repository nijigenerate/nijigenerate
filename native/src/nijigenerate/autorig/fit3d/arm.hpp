#pragma once

#include "skin.hpp"
#include "template_fit.hpp"

namespace nijigenerate::autorig::fit3d::detail {
struct ArmFit {
    std::array<Surface,2> parts;
    std::array<XYZ,3> joints;
    std::function<XYZ(XYZ)> forearmWarp;
};

ArmFit fitArm(const Template& stock,const M40TemplateFit& fitter,const TrunkRegistration& trunk,
    const Joints& joints,char side,MaskPtr anatomy,MaskPtr sleeve,MaskPtr hand,MaskPtr skin,
    std::span<Surface* const> body,std::optional<XY> handAnchor={});
}
