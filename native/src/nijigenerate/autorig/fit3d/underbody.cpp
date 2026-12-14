#include "underbody.hpp"

#include <set>
#include <stdexcept>

namespace nijigenerate::autorig::fit3d::detail {
namespace {
std::vector<double> axis(std::span<const XYZ> points,std::size_t dimension) {
    std::vector<double> result;
    for (const auto p : points) result.push_back(p[dimension]);
    return result;
}

XY extent(std::span<const XYZ> points,std::size_t dimension) {
    const auto [low,high]=std::minmax_element(points.begin(),points.end(),
        [=](XYZ a,XYZ b){return a[dimension]<b[dimension];});
    return {(*low)[dimension],(*high)[dimension]};
}

std::vector<Triangle> triangles(const Part& part) {
    std::vector<Triangle> result;
    for (const auto& primitive : part.primitives)
        result.insert(result.end(),primitive.triangles.begin(),primitive.triangles.end());
    return result;
}
}

XYZ skinBetween(XYZ base,XYZ child,double station,double start,double end) {
    if (end<=start) throw std::invalid_argument("Skinning requires a positive joint overlap");
    const auto weight=ease((station-start)/(end-start));
    return {mix(base[0],child[0],weight),mix(base[1],child[1],weight),mix(base[2],child[2],weight)};
}

SmoothMap::SmoothMap(std::vector<double> knots,std::vector<double> values)
    : knots_(std::move(knots)),values_(std::move(values)),tangents_(knots_.size()) {
    if (knots_.size()!=values_.size() || knots_.size()<2)
        throw std::invalid_argument("A smooth map needs two corresponding landmarks");
    std::vector<double> width,slope;
    for (std::size_t i=0;i+1<knots_.size();++i) {
        const auto distance=knots_[i+1]-knots_[i];
        if (!(distance>0.)) throw std::invalid_argument("Smooth map landmarks must increase");
        width.push_back(distance);
        slope.push_back((values_[i+1]-values_[i])/distance);
    }
    tangents_.front()=slope.front();
    tangents_.back()=slope.back();
    for (std::size_t i=1;i<slope.size();++i) if (slope[i-1]*slope[i]>0.) {
        const auto a=2.*width[i]+width[i-1],b=width[i]+2.*width[i-1];
        tangents_[i]=(a+b)/(a/slope[i-1]+b/slope[i]);
    }
}

double SmoothMap::operator()(double y) const {
    const auto i=std::clamp<std::ptrdiff_t>(std::upper_bound(knots_.begin(),knots_.end(),y)-knots_.begin()-1,
        0,static_cast<std::ptrdiff_t>(knots_.size())-2);
    const auto width=knots_[i+1]-knots_[i];
    const auto t=std::clamp((y-knots_[i])/width,0.,1.);
    const auto square=t*t,cube=square*t;
    const auto cubic=(2.*cube-3.*square+1.)*values_[i]+(cube-2.*square+t)*width*tangents_[i]+
        (-2.*cube+3.*square)*values_[i+1]+(cube-square)*width*tangents_[i+1];
    return cubic+std::min(y-knots_.front(),0.)*tangents_.front()+
        std::max(y-knots_.back(),0.)*tangents_.back();
}

M40Slices::M40Slices(std::span<const MeshView> parts,std::vector<double> rows) {
    std::vector<std::array<XYZ,2>> edges;
    double low=inf, high=-inf;
    for (const auto part : parts) {
        std::set<std::array<std::uint32_t,2>> unique;
        for (const auto& face : part.faces) for (std::size_t i=0;i<3;++i) {
            const auto [a,b]=std::minmax(face[i],face[(i+1)%3]);
            unique.insert({a,b});
        }
        for (const auto& [i,j] : unique) {
            const auto a=part.points[i],b=part.points[j];
            low=std::min({low,a[1],b[1]});
            high=std::max({high,a[1],b[1]});
            edges.push_back({a,b});
        }
    }
    rows_=rows.empty()?linspace(mix(low,high,.002),mix(low,high,.998),121):std::move(rows);
    for (const auto y : rows_) {
        XY horizontal{inf,-inf}, sagittal{inf,-inf};
        for (const auto& [a,b] : edges) {
            if ((a[1]<=y)==(b[1]<=y)) continue;
            const auto t=(y-a[1])/(b[1]-a[1]);
            const auto x=mix(a[0],b[0],t),z=mix(a[2],b[2],t);
            horizontal[0]=std::min(horizontal[0],x); horizontal[1]=std::max(horizontal[1],x);
            sagittal[0]=std::min(sagittal[0],z); sagittal[1]=std::max(sagittal[1],z);
        }
        if (horizontal[0]==inf) throw std::invalid_argument("The row does not cross a fitted surface");
        profile_[0].push_back((horizontal[0]+horizontal[1])*.5);
        profile_[1].push_back((horizontal[1]-horizontal[0])*.5);
        profile_[2].push_back((sagittal[0]+sagittal[1])*.5);
        sagittal_[0].push_back(sagittal[0]); sagittal_[1].push_back(sagittal[1]);
    }
}

XYZ M40Slices::at(double y) const {
    return {interpolate(y,rows_,profile_[0]),interpolate(y,rows_,profile_[1]),interpolate(y,rows_,profile_[2])};
}

XY M40Slices::depthBounds(double y) const {
    return {interpolate(y,rows_,sagittal_[0]),interpolate(y,rows_,sagittal_[1])};
}

LegRegistration::LegRegistration(std::vector<double> sourceKnots,std::vector<double> targetKnots,
    std::array<XYZ,3> sourceJoints,std::array<XYZ,3> targetJoints,M40Slices shape,
    XY thighScale,XY shinScale,XY kneeToCalf,double attachmentEnd)
    : height_(std::move(sourceKnots),std::move(targetKnots)),
      sourceX_(axis(sourceJoints,1),axis(sourceJoints,0)),sourceZ_(axis(sourceJoints,1),axis(sourceJoints,2)),
      targetX_(axis(targetJoints,1),axis(targetJoints,0)),targetZ_(axis(targetJoints,1),axis(targetJoints,2)),
      shape_(std::move(shape)),thighScale_(thighScale),shinScale_(shinScale),kneeToCalf_(kneeToCalf),
      attachmentEnd_(attachmentEnd) {
    if (!(kneeToCalf[0]<kneeToCalf[1]))
        throw std::invalid_argument("The calf must follow the knee");
    for (const auto increments : {thighScale,shinScale})
        for (const auto value : increments)
            if (!(value>0. && std::isfinite(value))) throw std::invalid_argument("Invalid leg section scale");
}

XY LegRegistration::scalesAt(double y) const {
    const auto weight=ease((y-kneeToCalf_[0])/(kneeToCalf_[1]-kneeToCalf_[0]));
    const auto correction=outlineStations_.empty()?0.:interpolate(y,outlineStations_,outlineCorrection_[0]);
    return {mix(thighScale_[0],shinScale_[0],weight)+correction,mix(thighScale_[1],shinScale_[1],weight)};
}

void LegRegistration::setOutline(std::vector<double> stations,std::array<std::vector<double>,2> correction) {
    outlineStations_=std::move(stations);
    outlineCorrection_=std::move(correction);
}

XYZ LegRegistration::warp(XYZ source) const {
    const auto y=height_(source[1]);
    const auto scale=scalesAt(source[1]);
    const auto offset=outlineStations_.empty()?0.:interpolate(source[1],outlineStations_,outlineCorrection_[1]);
    return {targetX_(y)+offset+(source[0]-sourceX_(source[1]))*scale[0],y,
        targetZ_(y)+(source[2]-sourceZ_(source[1]))*scale[1]};
}

double LegRegistration::depth(double y,double z) const {
    return targetZ_(height_(y))+(z-sourceZ_(y))*scalesAt(y)[1];
}

XYZ FootRegistration::warp(XYZ source) const {
    const auto u=(source[1]-bounds[0])/(bounds[1]-bounds[0]);
    const auto t=mix(start,1.,u);
    auto guide=sections.at(t);
    const auto clip=std::clamp(t,0.,1.);
    const auto& centers=sections.centers;
    const auto steps=centers.size()-1;
    const auto slope=t<0. ? centers[1][1]-centers[0][1] : centers.back()[1]-centers[steps-1][1];
    guide.center[1]+=(t-clip)*steps*slope;
    const auto base=shape.at(source[1]);
    const auto typical=shape.at((bounds[0]+bounds[1])*.5)[1];
    const auto widthScale=sections.at((1.+start)*.5).radius/std::max(typical,.012);
    double ratio=std::clamp(guide.radius/std::max(base[1],.012),.68*widthScale,1.5*widthScale);
    double z=guide.depth+(source[2]-ankleZ)*depthScale;
    if (leg) {
        const auto seat=std::min(source[1],ankleY);
        const auto [footBack,footFront]=shape.depthBounds(seat);
        const auto [legBack,legFront]=leg->shape().depthBounds(seat);
        const auto fraction=(source[2]-footBack)/std::max(footFront-footBack,std::numeric_limits<double>::epsilon());
        const auto seated=leg->depth(seat,mix(legBack,legFront,fraction));
        const auto weight=ease((source[1]-ankleY)/(leg->shape().rows().back()-ankleY));
        z=mix(seated,z,weight);
        ratio=mix(leg->scalesAt(source[1])[0],ratio,weight);
    }
    const auto offset=(source[0]-base[0])*ratio;
    XYZ fitted{guide.center[0]+guide.normal[0]*offset,guide.center[1]+guide.normal[1]*offset,z};
    if (leg) {
        const auto anchored=leg->warp(source);
        fitted=skinBetween({anchored[0],anchored[1],z},fitted,source[1],ankleY,leg->shape().rows().back());
    }
    return fitted;
}

NeckRegistration::NeckRegistration(const Template& stock,MeshView targetHead,const SmoothMap& height,
    std::function<XYZ(XYZ)> trunk) : trunk_(std::move(trunk)) {
    const auto& head=stock.parts.at("Face | fitted standard head");
    const auto& neck=stock.parts.at("Neck");
    const auto [headLow,headHigh]=extent(head.vertices,1);
    const auto [targetLow,targetHigh]=extent(targetHead.points,1);
    top_=extent(neck.vertices,1)[0];
    base_=extent(stock.parts.at("Torso").vertices,1)[0];
    const auto contact=top_+.10*(base_-top_);
    const auto targetTop=std::min(targetLow+(top_-headLow)/(headHigh-headLow)*(targetHigh-targetLow),
        height(base_)-.45*(height(base_)-height(top_)));
    contactY_=targetTop+(contact-top_)/(headHigh-headLow)*(targetHigh-targetLow);
    const auto headFaces=triangles(head),neckFaces=triangles(neck);
    const auto oldHead=M40Slices(std::array{MeshView{head.vertices,headFaces}}).at(contact);
    const auto oldNeck=M40Slices(std::array{MeshView{neck.vertices,neckFaces}}).at(contact);
    const auto fitted=M40Slices(std::array{targetHead}).at(contactY_);
    const auto ownWidth=extent(head.vertices,0),targetWidth=extent(targetHead.points,0);
    const auto scale=(targetWidth[1]-targetWidth[0])/(ownWidth[1]-ownWidth[0]);
    headScale_=std::clamp(fitted[1]/oldHead[1],.78*scale,1.22*scale);
    sourceCenter_={oldNeck[0],oldNeck[2]};
    targetCenter_={fitted[0]+(oldNeck[0]-oldHead[0])*headScale_,fitted[2]+(oldNeck[2]-oldHead[2])*headScale_};
    offsetY_=targetTop-height(top_);
}

XYZ NeckRegistration::warp(XYZ source) const {
    const auto base=trunk_(source);
    const XYZ fitted{targetCenter_[0]+(source[0]-sourceCenter_[0])*headScale_,
        base[1]+offsetY_,targetCenter_[1]+(source[2]-sourceCenter_[1])*headScale_};
    return skinBetween(fitted,base,source[1],top_,base_);
}
}
