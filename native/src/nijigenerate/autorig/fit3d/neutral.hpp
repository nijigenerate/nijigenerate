#pragma once

#include "depth.hpp"
#include "artwork.hpp"

namespace nijigenerate::autorig::fit3d::detail {
struct LayerFrame {
    std::string region,category;
    char side{};
};

struct RigSources {
    std::uint32_t root;
    std::map<std::uint32_t,LayerFrame> parts;
    std::map<std::uint32_t,unsigned> bones;
};

struct NeutralLayer {
    MaskPtr mask;
    std::string region,category;
    char side{};
    double order{};
    bool active{};
};

struct NeutralModel {
    std::vector<NeutralLayer> layers;
    Image composite;
    Joints joints;
    DepthBones bones;
    std::map<std::string,double,std::less<>> drawOrder;
    Frame frame;
};

// Canvas +Y is down. The artwork has already fixed the projection (x,y).
// For a section yawed about its local vertical, solve x = u*cos + z*sin
// for the unprojected lateral coordinate u before rotating the depth.
struct RestView {
    XY center{};
    double roll{},yaw{};
    double depth(XYZ p) const {
        if (yaw==0.) return p[2];
        const auto x=(p[0]-center[0])*std::cos(roll)+(p[1]-center[1])*std::sin(roll);
        return (p[2]-x*std::sin(yaw))/std::cos(yaw);
    }
};

struct RestViews {
    RestView body,face;
};

NeutralModel readNeutralModel(std::span<const std::uint8_t> inx,const SourceArtwork* artwork,
    const RigSources* sources=nullptr);
FittedBody fitRigSnapshot(std::span<const std::uint8_t> inx,const RigSources& sources);
FittedBody fitRigSnapshot(std::span<const std::uint8_t> inx,const RigSources& sources,RestViews& views);
}
