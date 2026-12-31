#pragma once

#include "template_fit.hpp"
#include "roles.hpp"

namespace nijigenerate::autorig::fit3d::detail {
std::array<Surface,2> fitChest(const Template& model,const M40TemplateFit& fitter,
    const TrunkRegistration& trunk,const Surface& torso,const Surface& guide,
    const FittingRoles& art,const Joints& joints,RestView& view);
}
