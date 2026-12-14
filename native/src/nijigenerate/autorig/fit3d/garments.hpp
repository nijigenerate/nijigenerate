#pragma once

#include "geometry.hpp"

namespace nijigenerate::autorig::fit3d::detail {
inline constexpr std::size_t GarmentRows=47, GarmentAcross=31;
using GarmentStations=std::array<double,GarmentRows>;

struct GarmentOutline {
    GarmentStations left{}, right{}, confidence{};
};
GarmentOutline outline(const Mask& mask,bool mirror=false);
std::pair<std::string,boost::json::object> skirtKind(const Mask& mask);
const std::string& panelTopologyId();

struct GarmentBase {
    std::string group;
    GarmentStations left{}, right{};
    std::vector<std::string> examples;

    std::array<GarmentStations,2> adaptedEdges(const Mask& mask,bool mirror=false) const;
    std::vector<double> skirtRadius(std::span<const double> stations,double sourceWidth) const;
    Surface panel(std::string name,MaskPtr mask,const SectionDepth& mount,
        std::span<const std::string> anchors,bool mirror=false,std::string zone="costume",bool rear=false) const;
};

struct GarmentExample {
    std::string name;
    MaskPtr mask;
    bool mirror{};
};
GarmentBase inferGarment(std::string group,std::span<const GarmentExample> observations);
}
