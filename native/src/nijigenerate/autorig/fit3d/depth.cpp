#include "depth.hpp"

namespace nijigenerate::autorig::fit3d::detail {
FittedEnvelope::FittedEnvelope(std::span<const MeshView> parts,std::vector<std::string> reference)
    : slices(parts),referenceNames(std::move(reference)) {
    for (const auto& part : parts) {
        views_[1].emplace_back(part.points,part.faces);
        std::vector<XYZ> rear(part.points.begin(),part.points.end());
        for (auto& point : rear) point[2]=-point[2];
        views_[0].emplace_back(rear,part.faces);
    }
}

double FittedEnvelope::bodyDepth(XY xy,int sign) const {
    auto nearest=-inf;
    for (const auto& chart : views_[sign>0]) nearest=std::max(nearest,chart.sample(xy,-inf));
    return nearest;
}

double FittedEnvelope::edge(XY xy,int sign,bool conform) const {
    if (conform) {
        const auto depth=bodyDepth(xy,sign);
        if (std::isfinite(depth)) return sign*depth;
    }
    const auto [center,radius,mid]=slices.at(xy[1]);
    const auto bounds=slices.depthBounds(xy[1]);
    const auto along=(xy[0]-center)/std::max(radius,1.);
    return mid+(bounds[sign>0]-mid)*std::sqrt(std::max(0.,1.-along*along));
}

XY FittedEnvelope::scaleAt(double y) const {
    const auto bounds=slices.depthBounds(y);
    return {std::max(slices.at(y)[1],1.),std::max((bounds[1]-bounds[0])*.5,1.)};
}

Relief::Relief(MaskPtr mask,const FittedEnvelope& support,int sign,bool closeFit,
    const GarmentBase* base,SupportDepth outer,bool mirror,bool surfaceDetail)
    : mask_(std::move(mask)),support_(support),sign_(sign),
      closeFit_(closeFit),surfaceDetail_(surfaceDetail),outer_(std::move(outer)),
      rows_(linspace(mask_->box[1],mask_->box[3],GarmentRows)) {
    std::array<GarmentStations,2> edges;
    if (base) {
        edges=base->adaptedEdges(*mask_,mirror);
    } else {
        const auto measured=outline(*mask_);
        edges={measured.left,measured.right};
    }
    for (std::size_t i=0;i<GarmentRows;++i) {
        axis_[i]=mask_->box[0]+(edges[1][i]+edges[0][i])*mask_->image.width*.5;
        radius_[i]=std::max((edges[1][i]-edges[0][i])*mask_->image.width*.5,1.);
    }
    gauge_=std::max(1.,std::min(double(mask_->image.width)/GarmentAcross,double(mask_->image.height)/GarmentRows));
}

double Relief::seat(XY xy) const {
    const auto support=support_.edge(xy,sign_,closeFit_);
    if (!outer_) return support;
    return sign_*std::max(sign_*support,sign_*outer_(xy,sign_));
}

std::array<std::vector<double>,2> Relief::section(std::span<const XY> xy,std::span<const double> distance) const {
    std::array<std::vector<double>,2> result;
    for (std::size_t i=0;i<xy.size();++i) {
        const auto [x,y]=xy[i];
        const auto axis=interpolate(y,rows_,axis_), radius=interpolate(y,rows_,radius_);
        const auto [width,depth]=support_.scaleAt(y);
        const auto along=(x-axis)/radius;
        const auto curvature=std::sqrt(std::max(0.,1.-along*along));
        const auto edge=std::sqrt(std::clamp(distance[i]/radius,0.,1.));
        const auto section=std::min(curvature,edge);
        const auto relief=depth*radius/(radius+width);
        const auto support=seat(xy[i]);
        auto lift=relief;
        if (surfaceDetail_) lift=std::min(relief,std::sqrt(depth*gauge_));
        else if (closeFit_) lift=relief*gauge_/(gauge_+radius);
        const auto outer=support+sign_*(gauge_+section*lift);
        const auto inner=closeFit_ ? support-sign_*gauge_ : outer-2.*sign_*gauge_;
        result[sign_<0].push_back(outer);
        result[sign_>0].push_back(inner);
    }
    return result;
}
}
