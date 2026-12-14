#pragma once

#include "template_fit.hpp"
#include "trunk.hpp"

namespace nijigenerate::autorig::fit3d::detail {
std::array<Surface,2> fitChest(const Template& model,const M40TemplateFit& fitter,
    const TrunkRegistration& trunk,const Surface& torso,const Surface& guide,MaskPtr painted,
    MaskPtr anatomy,const std::array<MaskPtr,2>& halves,const std::array<MaskPtr,2>& highlights,MaskPtr skin,
    double middle, bool explicitChest);
}
