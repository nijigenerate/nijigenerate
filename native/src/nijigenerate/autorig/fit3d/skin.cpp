#include "skin.hpp"

#include <numeric>

namespace nijigenerate::autorig::fit3d::detail {
namespace {
std::vector<XY> connectedOutline(std::span<const Mask* const> masks,std::span<const double> rows) {
    auto outline=paintedUnionExtents(masks.first(1),rows);
    for (const auto* mask : masks.subspan(1)) {
        const auto span=paintedUnionExtents(std::array{mask},rows);
        for (std::size_t i=0;i<rows.size();++i) {
            auto& [l,r]=outline[i];
            const auto [a,b]=span[i];
            if ((a<=r && b>=l) || r<l) { l=std::min(l,a); r=std::max(r,b); }
        }
    }
    return outline;
}

std::vector<double> monotone(const std::vector<double>& values) {
    if (values.back()<=values.front()) return values;
    std::vector<std::pair<double,std::size_t>> blocks;
    for (const auto value : values) {
        blocks.emplace_back(value,1);
        while (blocks.size()>1 && blocks[blocks.size()-2].first>blocks.back().first) {
            const auto [right,nr]=blocks.back();
            blocks.pop_back();
            auto& [left,nl]=blocks.back();
            left=(nl*left+nr*right)/(nl+nr);
            nl+=nr;
        }
    }
    std::vector<double> result;
    for (const auto& [level,count] : blocks)
        result.insert(result.end(),count,std::clamp(level,values.front(),values.back()));
    result.front()=values.front();
    result.back()=values.back();
    return result;
}
}

Surface joinedSurface(std::span<Surface* const> parts) {
    Surface result;
    for (const auto* part : parts) {
        const auto offset=static_cast<std::uint32_t>(result.points.size());
        result.points.insert(result.points.end(),part->points.begin(),part->points.end());
        for (const auto& [i,j,k] : part->faces) result.faces.push_back({i+offset,j+offset,k+offset});
    }
    return result;
}

void distributePoints(const Surface& joined,std::span<Surface* const> parts) {
    auto it=joined.points.begin();
    for (auto* part : parts) {
        std::copy_n(it,part->points.size(),part->points.begin());
        it+=part->points.size();
    }
}

void fitArtworkOutline(Surface& surface,std::span<const Mask* const> masks,double start,double end,
    const std::function<double(double)>& weight,std::optional<double> inset) {
    double low=inf,high=-inf;
    for (const auto& face : surface.faces) for (const auto v : face) {
        low=std::min(low,surface.points[v][1]);
        high=std::max(high,surface.points[v][1]);
    }
    start=std::max(start,low+.01);
    end=std::min(end,high-.01);
    if (end<=start) return;
    const auto rows=linspace(start,end,1+std::max(2.,std::ceil(2.*(end-start))));
    const M40Slices section(std::array{MeshView{surface.points,surface.faces}},rows);
    auto drawn=inset?connectedOutline(masks,rows):paintedUnionExtents(masks,rows);
    std::array<std::vector<double>,2> outline,target,displacement;
    std::vector<double> observed;
    std::vector<bool> visible;
    for (std::size_t i=0;i<rows.size();++i) {
        const auto [center,radius,depth]=section.at(rows[i]);
        outline[0].push_back(center-radius);
        outline[1].push_back(center+radius);
        const auto [l,r]=drawn[i];
        visible.push_back(std::isfinite(l) && std::isfinite(r) && r>l);
        if (visible.back()) {
            observed.push_back(rows[i]);
            target[0].push_back(l);
            target[1].push_back(r);
        }
    }
    if (observed.empty()) return;
    for (std::size_t i=0;i<rows.size();++i)
        drawn[i]={interpolate(rows[i],observed,target[0]),interpolate(rows[i],observed,target[1])};
    const auto count=static_cast<int>(rows.size());
    for (int i=0;i<count;++i) {
        XY destination{};
        if (inset) {
            const auto reach=static_cast<int>(std::ceil(2.*(*inset)/(rows[1]-rows[0])));
            auto left=-inf,right=inf;
            for (int j=std::max(0,i-reach);j<=std::min(count-1,i+reach);++j) {
                left=std::max(left,drawn[j][0]);
                right=std::min(right,drawn[j][1]);
            }
            left+=*inset;
            right-=*inset;
            const auto [center,radius,depth]=section.at(rows[i]);
            const auto available=(right-left)*.5;
            visible[i]=visible[i] && available>=.48*radius;
            if (visible[i]) {
                const auto width=std::min(radius,available);
                const auto middle=std::clamp(center,left+width,right-width);
                destination={middle-width,middle+width};
            }
        } else {
            constexpr std::array weights{1.,4.,6.,4.,1.};
            for (int n=-2;n<=2;++n) for (std::size_t side=0;side<2;++side)
                destination[side]+=drawn[std::clamp(i+n,0,count-1)][side]*weights[n+2]/16.;
        }
        for (std::size_t side=0;side<2;++side)
            displacement[side].push_back(visible[i]?weight(rows[i])*(destination[side]-outline[side][i]):0.);
    }
    for (auto& p : surface.points) if (start<p[1] && p[1]<end) {
        const auto left=interpolate(p[1],rows,outline[0]),right=interpolate(p[1],rows,outline[1]);
        const auto u=std::clamp((p[0]-left)/std::max(right-left,std::numeric_limits<double>::epsilon()),0.,1.);
        p[0]+=mix(interpolate(p[1],rows,displacement[0]),interpolate(p[1],rows,displacement[1]),u);
    }
}

void fitPelvisOutline(Surface& surface,const TrunkRegistration& trunk) {
    const auto& registration=trunk.pelvisDetails();
    const auto seam=registration.at("hip_top_y_px").to_number<double>();
    const auto thigh=registration.at("thigh_axis_y_px").to_number<double>();
    const auto first=std::max(registration.at("waist_y_px").to_number<double>(),2.*seam-thigh);
    const auto rows=linspace(first,thigh,97);
    const M40Slices section(std::array{MeshView{surface.points,surface.faces}},rows);
    std::array<std::vector<double>,2> outline;
    for (const auto y : rows) {
        const auto [center,radius,depth]=section.at(y);
        outline[0].push_back(radius-center);
        outline[1].push_back(radius+center);
    }
    const std::array fitted{monotone(outline[0]),monotone(outline[1])};
    for (auto& p : surface.points) if (first<p[1] && p[1]<thigh) {
        const auto left=interpolate(p[1],rows,outline[0]),right=interpolate(p[1],rows,outline[1]);
        const auto u=std::clamp((p[0]+left)/(left+right),0.,1.);
        p[0]+=mix(left-interpolate(p[1],rows,fitted[0]),interpolate(p[1],rows,fitted[1])-right,u);
    }
}
}
