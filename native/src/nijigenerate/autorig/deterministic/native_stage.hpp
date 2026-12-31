#pragma once
#include <nijigenerate/autorig/fit3d/fit.hpp>
#include "contracts.hpp"
#include "native_commands.hpp"
#include "native_mapping.hpp"
#include "native_numbers.hpp"
#include "native_processor.hpp"
#include <nijigenerate/autorig/framework.hpp>
#include <span>
#include <vector>
namespace nijigenerate::actions { class AsyncGroupAction; }
namespace nicxlive::core::nodes { class GridDeformer; }
namespace nijigenerate::autorig::deterministic::native_detail {
using Json=core::settings::SettingsJsonValue;
using Task=std::shared_ptr<framework::AutoRigTaskContext>;
using NodeRef=std::shared_ptr<nicxlive::core::nodes::Node>;
using PuppetRef=std::shared_ptr<nicxlive::core::Puppet>;
using ParameterRef=std::shared_ptr<nicxlive::core::param::Parameter>;
Json reviewSettings(Task);
Json reviewModel(Task);
std::shared_ptr<commands::Context> editorContext(compat::Slice<NodeRef> nodes={});
ParameterRef rigParameter(const Json& state, const PuppetRef& puppet, framework::Text key);
Json verifySourceFrames(Json,Task,bool collectFailures=false);
Json renderFrame(Task,framework::Text,Json cameraFrame={});
Json renderValidation(Json,Task);
std::vector<std::uint8_t> captureEditorSignatureInput(PuppetRef);
compat::RetainedString editorSignature(std::vector<std::uint8_t>);
compat::RetainedString editorSignature(PuppetRef);
void settleDepthRefresh(Task);
Json observeModel(Json,Task);
Json prepareSourceGroups(Json,Task);
void moveFittedSurfaceUnit(NodeRef unit,NodeRef parent);
void setRigGridAxes(std::shared_ptr<nicxlive::core::nodes::GridDeformer> grid,
    std::span<const float> xs, std::span<const float> ys);
Json meshParts(Json,Json,Task,const std::shared_ptr<actions::AsyncGroupAction>&);
Json registerSourceUV(Json,Task,const std::shared_ptr<actions::AsyncGroupAction>&);
Json prepareFeatureComposites(Json,Json,Task);
Json registerDomainParents(Json,Json,Task);
Json buildRig(Json,Json,Task,framework::AutoRigTargetAssociations&);
Json applyControls(Json,Task);
Json weldShoulders(Json,Task);
struct FixedFootPlan { framework::Text modelDigest; Json report; };
struct CheekPlan { framework::Text modelDigest; Json report; };
struct RearCapPlan {
    framework::Text modelDigest;
    Json silhouettes;
};
RearCapPlan planRearCap(Json,Json,Task);
Json applyRearCap(const RearCapPlan&,Task);
Json applyFixedFootCorrections(Json,Json,Task);
Json applyCheekCorrections(Json,Json,Task);
Json validateDepthInputs(Json,Json,Task);
Json applyFittedBodyDepth(Json,Json,Task,framework::AutoRigTargetAssociations&);
Json stabilizeFittedBodyGrids(Json,Task);
Json applyFittedBodyContours(Json,const Json&,Task);
Json bakeAngles(Json,Json,Task);
Json verifyRig(Json,Json,Task);
Json applyPhysics(Json,Json,Task);
}
namespace nijigenerate::autorig::deterministic::native {
fit3d::FittedBody ngRigFitBody3d(std::span<const fit3d::PartDeformation> parts,fit3d::Frame frame);
fit3d::FittedBody ngRigFitBody3d(std::span<const std::uint8_t> inx,std::string_view garmentJson,
    const fit3d::FaceMesh* adjustedHead=nullptr,const fit3d::SourceArtwork* artwork=nullptr);
std::string ngRigInferBody3dGarments(std::span<const fit3d::GarmentTrainingModel> examples);
core::settings::SettingsJsonValue ngRigNativeStage(compat::RetainedStringSlice stage,
    core::settings::SettingsJsonValue state,core::settings::SettingsJsonValue program,
    compat::ConstSlice<std::uint8_t> model,std::shared_ptr<framework::AutoRigTaskContext> task);
}
