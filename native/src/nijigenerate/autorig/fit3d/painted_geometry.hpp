#pragma once
#include "artwork.hpp"

namespace nijigenerate::autorig::fit3d::detail {
std::vector<XY> paintedUnionExtents(std::span<const Mask* const> masks,std::span<const double> rows);
XY paintedCenterExtents(const Mask& mask,XY center);
std::optional<XY> paintedCrotch(const Mask* torso,const std::array<MaskPtr,2>& legs,double pelvisX);
std::optional<double> paintedWaist(const Mask* torso,XYZ chest,XYZ spine);

struct LegEvidence {
    MaskPtr mask;
    std::vector<MaskPtr> layers;
};
struct Knee {
    XYZ point;
    std::string source;
};
std::array<Knee,2> artworkKnees(const Template& stock,const Joints& joints,
    const std::array<LegEvidence,2>& evidence);
}
