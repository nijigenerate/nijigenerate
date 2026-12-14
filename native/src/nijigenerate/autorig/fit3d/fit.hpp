#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <variant>

namespace nijigenerate::autorig::fit3d {

using XY = std::array<double, 2>;
using XYZ = std::array<double, 3>;
using Triangle = std::array<std::uint32_t, 3>;
using Bytes = std::vector<std::uint8_t>;
using RGB = std::array<std::uint8_t, 3>;

struct Primitive {
    int material{-1};
    std::vector<Triangle> triangles;
};

struct Part {
    std::string name;
    XYZ pivot{};
    std::vector<XYZ> vertices;
    std::vector<XYZ> normals;
    std::vector<XY> uv;
    std::vector<Primitive> primitives;
};

struct Template {
    std::string sourceSha256;
    std::map<std::string, Part, std::less<>> parts;
};

Template ngReadBodySurfaceTemplate(std::string_view json);
const Template& ngM40BodySurfaceTemplate();
std::string_view ngM40GarmentLibrary();

struct ArtworkPixels {
    std::array<int,4> box{};
    Bytes rgba;
    std::vector<std::string> names;
};

// Original artwork in canvas coordinates. The layers are in paint order, and
// the composite covers the whole canvas. The caller owns the pixel buffers.
struct SourceArtwork {
    std::span<const ArtworkPixels> layers;
    const ArtworkPixels& composite;
};

struct GarmentTrainingModel {
    std::string_view name;
    std::span<const std::uint8_t> inx;
    const SourceArtwork* artwork{};
};

struct Frame {
    double centerX{},floor{},scale{};
};

struct Image {
    std::size_t width{},height{};
    Bytes rgba;
};

struct Mask {
    Image image;
    std::array<int,4> box{};
    std::vector<std::string> names;
    bool contains(XY point) const;
};
using MaskPtr = std::shared_ptr<const Mask>;

// Head template coordinates are right, down and forward. The two face lists
// carry the textured anterior surface and the solid posterior surface.
struct FaceMesh {
    std::vector<XYZ> points;
    std::vector<XY> uv;
    std::array<std::vector<Triangle>,2> faces;
    Image artwork;
};

struct FittedMesh {
    std::string name,zone;
    // Mesh coordinates are right, up and forward, measured in meters.
    std::vector<XYZ> points,normals;
    std::vector<XY> uv;
    std::vector<Triangle> faces;
    Bytes textured;
    MaskPtr mask,frontMask,reverseMask;
    std::optional<RGB> solidRgb,reverseRgb;
    bool cutout{};
    std::string metadata;
};

struct FittedBody {
    // Mapping used to place the original artwork coordinates in the mesh frame.
    Frame frame;
    std::vector<FittedMesh> meshes;
    // Anatomical origins in the same artwork coordinates used for fitting.
    std::map<std::string,XYZ,std::less<>> bodyJoints;
};

struct Section {
    XY center{},normal{};
    double radius{},depth{};
};

struct SectionFit {
    std::vector<Section> sections;
    XY interval{0.,1.};
};

struct PartDeformation {
    std::string templatePart,name,zone;
    std::variant<SectionFit,std::vector<XYZ>> deformation;
    std::shared_ptr<const ArtworkPixels> artwork;
    std::optional<std::array<std::uint8_t,3>> solidRgb;
};

// Inputs carry neutral-plane pixel coordinates from the owning AutoRig operation.
FittedBody ngFitBody3d(const Template& model,std::span<const PartDeformation> parts,Frame frame);
// Fit using the neutral armature and part artwork embedded in a saved INX.
FittedBody ngFitBody3d(const Template& model,std::span<const std::uint8_t> inx,std::string_view garmentJson,
    const FaceMesh* adjustedHead=nullptr,const SourceArtwork* artwork=nullptr);
std::string ngInferBody3dGarments(const Template& model,std::span<const GarmentTrainingModel> examples);

} // namespace nijigenerate::autorig::fit3d
