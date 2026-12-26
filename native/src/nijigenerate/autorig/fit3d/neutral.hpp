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

NeutralModel readNeutralModel(std::span<const std::uint8_t> inx,const SourceArtwork* artwork,
    const RigSources* sources=nullptr);
FittedBody fitRigSnapshot(std::span<const std::uint8_t> inx,const RigSources& sources);
}
