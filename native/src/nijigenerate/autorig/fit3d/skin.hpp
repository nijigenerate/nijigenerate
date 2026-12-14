#pragma once

#include "trunk.hpp"

namespace nijigenerate::autorig::fit3d::detail {
Surface joinedSurface(std::span<Surface* const> parts);
void distributePoints(const Surface& joined,std::span<Surface* const> parts);
void fitArtworkOutline(Surface& surface,std::span<const Mask* const> masks,double start,double end,
    const std::function<double(double)>& weight,std::optional<double> inset={});
void fitPelvisOutline(Surface& surface,const TrunkRegistration& trunk);
}
