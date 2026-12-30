#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <span>
#include <vector>

namespace nijigenerate::autorig::deterministic::native_detail::seam_detail {

// Walk the upper edge of the actual arm mesh from the lateral contact
// towards the neck. Stop at the turn into the medial wall or a gap in
// the torso. Never manufacture driver samples on the torso silhouette.
template<class Point,class Contact,class Overlap>
std::vector<bool> outerShoulderRim(std::span<const Point> arm,std::span<const std::uint16_t> faces,
        std::array<double,4> shoulder,const Contact& contact,const Overlap& overlaps) {
    const auto [x,y,nx,ny]=shoulder;
    using Edge=std::array<std::uint16_t,2>;
    std::map<Edge,unsigned> counts;
    for (std::size_t i=0;i+2<faces.size();i+=3) for (unsigned j=0;j<3;++j) {
        const auto a=faces[i+j],b=faces[i+(j+1)%3];
        ++counts[{std::min(a,b),std::max(a,b)}];
    }
    const auto lateral=[&](Point v) { return (v.x-x)*nx+(v.y-y)*ny; };
    const auto height=[&](Point v) { return ((v.x-x)*ny-(v.y-y)*nx)*(nx>=0. ? 1. : -1.); };
    std::vector<Edge> boundary;
    for (const auto& [edge,count] : counts) if (count==1) boundary.push_back(edge);
    const auto exposed=[&](Point p) {
        for (const auto& [a,b] : boundary) {
            const double s=lateral(arm[a])-lateral(p),t=lateral(arm[b])-lateral(p);
            if ((s>0.)==(t>0.)) continue;
            if (std::lerp(height(arm[a]),height(arm[b]),s/(s-t))>height(p)) return false;
        }
        return true;
    };
    std::vector<bool> selected(arm.size());
    std::vector<std::vector<std::size_t>> next(arm.size());
    std::vector<std::size_t> queue;
    for (auto [a,b] : boundary) {
        if (lateral(arm[a])<lateral(arm[b])) std::swap(a,b);
        const auto run=lateral(arm[a])-lateral(arm[b]);
        if (lateral(arm[b])>0. || run<=0. || height(arm[a])<=0. || height(arm[b])<=0.) continue;
        // A predominantly vertical edge belongs to the inner return.
        if (std::abs(height(arm[a])-height(arm[b]))>run) continue;
        if (!overlaps(arm[b]) || !exposed(arm[b])) continue;
        next[a].push_back(b);
        if (lateral(arm[a])>0. && contact(arm[a]) && overlaps(arm[a])) queue.push_back(a);
    }
    for (std::size_t i=0;i<queue.size();++i) for (const auto j : next[queue[i]]) {
        if (selected[j]) continue;
        selected[j]=true;
        queue.push_back(j);
    }
    return selected;
}

} // namespace nijigenerate::autorig::deterministic::native_detail::seam_detail
