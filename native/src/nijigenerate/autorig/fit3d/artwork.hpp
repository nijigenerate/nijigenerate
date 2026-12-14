#pragma once
#include "geometry.hpp"

namespace nijigenerate::autorig::fit3d::detail {
struct ArtworkLayer {
    std::string name;
    std::array<int,4> box;
    Image image;
};

struct Artwork {
    std::array<std::size_t,2> size{};
    std::vector<ArtworkLayer> layers;
    Image merged;
    MaskPtr mask(std::span<const std::string> names,bool required=true) const;
};

struct DepthBone {
    XYZ position,restHead,restTail;
};
using DepthBones=std::map<std::string,DepthBone,std::less<>>;
using Joints=std::map<std::string,XYZ,std::less<>>;

std::string artworkKey(std::string_view name);
XY alphaCenter(const Mask& mask);
void composite(Image& target,const Image& layer,std::size_t left,std::size_t top);
Image crop(const Image& image,std::array<int,4> box);
MaskPtr crop(const Mask& mask,std::array<int,4> box);
Image solidImage(std::size_t width,std::size_t height,std::array<std::uint8_t,4> value);
Image resizeLanczos(const Image& image,std::size_t width,std::size_t height);
Image resizeBox(const Image& image,std::size_t width,std::size_t height);
RGB dominantColor(const Image& image);
}
