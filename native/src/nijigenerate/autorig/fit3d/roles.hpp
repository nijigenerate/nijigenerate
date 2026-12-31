#pragma once

#include "neutral.hpp"
#include "trunk.hpp"

namespace nijigenerate::autorig::fit3d::detail {
struct FittingRoles {
    RestView faceView;
    bool fittedBodice{};
    TrunkArtwork trunk;
    MaskPtr face,scalp,torso,neck,neckAnatomy,neckTrim,pelvis,chest,chestAnatomy,chestOuter,chestTrim,topwear,corset;
    MaskPtr skirt,hem,rearSkirt,dress,apron,hipCover,waistband,skirtStrap,rearSkirtStrap;
    std::array<MaskPtr,2> bust,highlights,arms,armArt,sleeves,hands,feet,legArt;
    std::array<std::array<MaskPtr,5>,2> fingers;
    std::array<std::optional<XY>,2> handAnchors;
    std::vector<MaskPtr> frills,integratedClothing;
    bool chestPrimary{};
    // Shape evidence is independent of the owner of a layer's texture.
    struct ContourSource {
        MaskPtr mask;
        bool localized{};
    };
    std::vector<ContourSource> chestContours;
    std::vector<MaskPtr> integratedApron;
    bool compositeSkirt{};
    bool compositeDress{};
    std::array<bool,2> compositeSleeve{};
    std::array<bool,2> bareFoot{};
    std::map<std::string,MaskPtr,std::less<>> panels;
};

MaskPtr mergeMasks(std::span<const MaskPtr> masks);
MaskPtr trimMask(const Mask& mask,std::array<int,4> bounds);
MaskPtr compositeColor(const NeutralModel& model,MaskPtr mask,std::span<const MaskPtr> excluded={});
FittingRoles resolveRoles(const Template& stock,const NeutralModel& model);
}
