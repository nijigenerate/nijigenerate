#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <span>
#include <vector>

namespace nijigenerate::autorig::fit3d::detail {

// Find the smallest smooth change to the existing relief that clears the
// adjacent layers. Penalizing differences of offsets preserves the panel's
// original slope. A contact bounds motion on one side only.
inline std::vector<double> fitDepthLayer(std::span<const double> depth,std::span<const double> low,
        std::span<const double> high,std::array<std::size_t,2> shape) {
    const auto [width,height]=shape;
    std::vector<double> field(depth.size());
    std::vector<std::size_t> active;
    for (std::size_t i=0;i<depth.size();++i) {
        if (!std::isfinite(depth[i])) continue;
        field[i]=std::clamp(depth[i],low[i],high[i])-depth[i];
        active.push_back(i);
    }
    const auto neighbors=[&](std::size_t i,auto visit) {
        if (i%width) visit(i-1);
        if (i%width+1<width) visit(i+1);
        if (i>=width) visit(i-width);
        if (i+width<width*height) visit(i+width);
    };
    // Projected Gauss-Seidel on displacement + squared gradient. The
    // smoothing length is two sampling intervals, independent of Z clearance.
    constexpr double stiffness=4.;
    for (int pass=0;pass<64;++pass) {
        double change=0.;
        for (const auto i : active) {
            double sum=0.,count=0.;
            neighbors(i,[&](auto j) {
                if (std::isfinite(depth[j])) { sum+=field[j]; ++count; }
            });
            const auto target=stiffness*sum/(1.+stiffness*count);
            const auto next=std::clamp(target,low[i]-depth[i],high[i]-depth[i]);
            change=std::max(change,std::abs(next-field[i]));
            field[i]=next;
        }
        if (change<1.e-4) break;
    }
    // Bilinear samples at the silhouette need the outermost cell too.
    // Extend to that cell only after solving, so gaps don't join panels.
    for (std::size_t i=0;i<depth.size();++i) if (!std::isfinite(depth[i])) {
        double sum=0.,count=0.;
        neighbors(i,[&](auto j) {
            if (std::isfinite(depth[j])) { sum+=field[j]; ++count; }
        });
        if (count) field[i]=sum/count;
    }
    return field;
}

}
