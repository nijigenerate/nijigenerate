#pragma once

#include "garments.hpp"
#include "underbody.hpp"

namespace nijigenerate::autorig::fit3d::detail {
class FittedEnvelope {
public:
    FittedEnvelope(std::span<const MeshView> parts,std::vector<std::string> referenceNames);
    double edge(XY xy,int sign,bool conform=true) const;
    double bodyDepth(XY xy,int sign) const;
    XY scaleAt(double y) const;
    M40Slices slices;
    std::vector<std::string> referenceNames;
private:
    std::array<std::vector<AnteriorChart>,2> views_;
};

using SupportDepth = std::function<double(XY,int)>;

class Relief {
public:
    Relief(MaskPtr mask,const FittedEnvelope& support,int sign,bool closeFit,
        const GarmentBase* base,SupportDepth outer,bool mirror,bool surfaceDetail);
    std::array<std::vector<double>,2> section(std::span<const XY> xy,std::span<const double> distance) const;
    double seat(XY xy) const;
    double gauge() const { return gauge_; }
    const Mask& mask() const { return *mask_; }
    const FittedEnvelope& support() const { return support_; }
    bool closeFit() const { return closeFit_; }
private:
    MaskPtr mask_;
    const FittedEnvelope& support_;
    int sign_;
    bool closeFit_,surfaceDetail_;
    SupportDepth outer_;
    std::vector<double> rows_;
    GarmentStations axis_{},radius_{};
    double gauge_{};
};

Surface joinedShell(std::string name,MaskPtr combined,const Relief& front,const Relief& rear,
    std::string zone,bool sewSides);
}
