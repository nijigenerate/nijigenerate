#pragma once
#include "painted_geometry.hpp"
#include "underbody.hpp"

namespace nijigenerate::autorig::fit3d::detail {
struct TrunkArtwork {
    MaskPtr skin,torso,skirt,pelvis,waistband;
    std::vector<MaskPtr> cover;
    std::array<LegEvidence,2> legs;
    std::array<std::array<MaskPtr,2>,2> shoulders;
};

class TrunkRegistration {
public:
    TrunkRegistration(const Template& stock,const Joints& joints,const TrunkArtwork& artwork);
    XYZ warp(XYZ source) const;
    double height(double sourceY) const;
    double scale() const { return scale_; }
    double shoulderScale() const { return shoulderScale_; }
    const std::array<Knee,2>& knees() const { return knees_; }
    const boost::json::object& pelvisDetails() const { return pelvisDetails_; }
    const boost::json::object& details() const { return details_; }
    const SmoothMap& heightMap() const { return *height_; }
    bool hasPaintedCrotch() const { return paintedCrotch_; }
    double stockCrotchY() const { return sourceRows_[5]; }
    XY scalesAt(double y) const;
    void setJoinedNormals(Surface& surface) const;
private:
    void limitTrunkWidth(const M40Slices& section,const Joints& joints,const TrunkArtwork& artwork,double ribs);
    using Profile=std::array<std::vector<double>,4>;
    std::array<Knee,2> knees_;
    std::optional<SmoothMap> height_;
    std::vector<double> sourceRows_,axis_,rows_,width_,offset_,depth_,joinRows_;
    Profile joinBefore_,joinAfter_;
    double scale_{},shoulderScale_{};
    boost::json::object pelvisDetails_;
    boost::json::object details_;
    bool paintedCrotch_{};
};

struct RegisteredLeg {
    LegRegistration registration;
    Surface guide;
};

RegisteredLeg registerLeg(const Template& model,const TrunkRegistration& trunk,
    const Joints& joints,char side,MaskPtr skin,MaskPtr outline,MaskPtr skirt,MaskPtr foot,
    XYZ ankle,const FootRegistration* shoe=nullptr,const Mask* hipCover=nullptr);
FootRegistration registerFoot(const Template& model,char side,const Surface& guide,
    double start,double trunkScale);
XYZ fittedLeg(const TrunkRegistration& trunk,const LegRegistration& leg,XYZ source);
}
