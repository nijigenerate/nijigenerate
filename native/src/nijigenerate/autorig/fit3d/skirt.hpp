#pragma once
#include "geometry.hpp"

namespace nijigenerate::autorig::fit3d::detail {
struct SkirtProfile {
    std::vector<double> center,radius;
    XY hemRange;
};
boost::json::object skirtWithSideDrapes(const Mask& front,const Mask* rear,const std::array<XYZ,2>& hips);

SkirtProfile silhouetteProfile(const Mask& mask,std::span<const double> heights,std::span<const double> prior);
std::vector<double> hemHeights(const Mask& mask,std::span<const double> x,double fallback);
Surface clothShell(std::string name,MaskPtr mask,const Mask& hemMask,
    std::span<const XY> centers,std::span<const double> width,std::span<const double> centerDepth,
    std::span<const double> front,std::span<const double> back,XY hemRange);
}
