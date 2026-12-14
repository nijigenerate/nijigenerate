#pragma once

#include "depth.hpp"
#include "artwork.hpp"

namespace nijigenerate::autorig::fit3d::detail {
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

NeutralModel readNeutralModel(std::span<const std::uint8_t> inx,const SourceArtwork* artwork);
}
