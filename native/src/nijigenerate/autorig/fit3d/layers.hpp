#pragma once

#include "artwork.hpp"

namespace nijigenerate::autorig::fit3d::detail {
using LayerRanks=std::map<std::string,double,std::less<>>;

class ArtworkOrder {
public:
    ArtworkOrder(const Artwork& artwork,LayerRanks native);
    std::vector<XY> ranks(std::span<const std::string> names,std::span<const XY> xy,
        std::span<const std::string> seam={});
private:
    const Artwork& artwork_;
    LayerRanks native_,paint_;
    std::map<std::string,MaskPtr,std::less<>> masks_;
};

void layerGarments(std::span<Surface> panels,std::span<const Surface> supports,ArtworkOrder& order);
}
