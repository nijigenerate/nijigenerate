#include "native_stage.hpp"

namespace nijigenerate::autorig::deterministic::native {
fit3d::FittedBody ngRigFitBody3d(std::span<const fit3d::PartDeformation> parts,fit3d::Frame frame) {
    return fit3d::ngFitBody3d(fit3d::ngM40BodySurfaceTemplate(),parts,frame);
}

fit3d::FittedBody ngRigFitBody3d(std::span<const std::uint8_t> inx,std::string_view garmentJson,
    const fit3d::FaceMesh* adjustedHead,const fit3d::SourceArtwork* artwork) {
    return fit3d::ngFitBody3d(fit3d::ngM40BodySurfaceTemplate(),inx,garmentJson,adjustedHead,artwork);
}

std::string ngRigInferBody3dGarments(std::span<const fit3d::GarmentTrainingModel> examples) {
    return fit3d::ngInferBody3dGarments(fit3d::ngM40BodySurfaceTemplate(),examples);
}
}
