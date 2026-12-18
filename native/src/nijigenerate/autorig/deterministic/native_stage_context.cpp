#include <nijigenerate/autorig/worker_model.hpp>
#include "detail/native_stage.hpp"
#include "native_stage.hpp"
#include "native_signature.hpp"
#include "detail/evidence.hpp"
#include <nijigenerate/project.hpp>
#include <nijigenerate/core/thread_context.hpp>
#include <nijigenerate/autorig/json.hpp>
#include <nijigenerate/commands/depth/detail/bone_flush.hpp>
#include <nijigenerate/commands/depth/detail/bone_pivot_cache.hpp>
#include <nijigenerate/commands/depth/bone_effective_pivots.hpp>
#include <nijigenerate/viewport/vertex/package.hpp>
#include <nodes/grid_deformer.hpp>
#include <serde_json.hpp>
#include <chrono>
namespace nijigenerate::autorig::deterministic::native_detail {
using namespace evidence::detail;
void setRigGridAxes(std::shared_ptr<nicxlive::core::nodes::GridDeformer> grid,
        std::span<const float> xs, std::span<const float> ys) {
    // Apply the new lattice through the editor path so existing deform keys are
    // resampled before any Depth Bone result can update an individual key.
    nicxlive::core::math::Vec2Array vertices(xs.size() * ys.size());
    std::size_t index = 0;
    for (const float y : ys)
        for (const float x : xs)
            vertices[index++] = nicxlive::core::math::Vec2{x, y};
    compat::RetainedString error;
    const bool applied = viewport::vertex::ngApplyDeformableVerticesFromCommand(
        std::move(grid), std::move(vertices), error);
    enforceNativeLazy(applied, [&] { return error; }, __LINE__);
}

Json reviewSettings(Task task) {return task->hasInput("review")?task->input("review").json:Json{};}
std::shared_ptr<commands::Context> editorContext(compat::Slice<NodeRef> nodes) {
    enforceNative(workerModelActive || core::thread_context::ngIsMainThreadOrUnattached(),"Rig editor access requires the model owner",223);
    auto context=createNativeObject<commands::Context>();context->puppet(project::incActivePuppet());
    if(!nodes.isNull())context->nodes(nodes);return context;
}
ParameterRef parameterByName(PuppetRef puppet,framework::Text name) {
    const auto parameters=puppet->parameters;
    for(auto p:parameters)if(p->getName().view()==name.view())return p;
    throw compat::ThrowableException(nativeText({"Rig parameter not found: ",name.view()}),
        compat::RetainedString::fromStaticLiteral("source/nijigenerate/autorig/deterministic/native.d"),231);
}
Json textureMapping(std::shared_ptr<nicxlive::core::nodes::Part> part) {
    enforceNative(workerModelActive || core::thread_context::ngIsMainThreadOrUnattached(),"Rig mesh snapshot requires the model owner",253);
    auto mesh=part->getMesh();core::settings::SettingsJsonArray coordinates,texture,triangles;
    for(auto v:mesh.vertices)coordinates.append(array({v.x,v.y}));
    for(auto uv:mesh.uvs)texture.append(array({uv.x,uv.y}));
    enforceNative(mesh.indices.size()%3==0,"Invalid native triangle index count",258);
    for(std::size_t i=0;i<mesh.indices.size()/3;++i)triangles.append(array({mesh.indices[i*3],mesh.indices[i*3+1],mesh.indices[i*3+2]}));
    return objectEvidence({{stringLiteralEvidence("vertices"),coordinates},{stringLiteralEvidence("uv"),texture},{stringLiteralEvidence("triangles"),triangles}});
}
compat::RetainedString captureEditorSignatureInput(PuppetRef puppet) {
    enforceNative(workerModelActive || core::thread_context::ngIsMainThreadOrUnattached(),"Rig model snapshot requires the model owner",395);
    auto writer = createNativeObject<nicxlive::core::serde::TypedJsonWriter>();
    writer->serializeValue(puppet);
    writer->flush();
    const auto& encoded = writer->str();
    return compat::RetainedString::retainedView(writer, encoded.data(), encoded.size());
}
compat::RetainedString editorSignature(compat::RetainedString encoded) {
    auto snapshot = json::ngParseAutoRigJson(encoded);
    authoredState(indexNative(snapshot, "nodes"));
    return contracts::ngRigDigest(snapshot).retainedString();
}
compat::RetainedString editorSignature(PuppetRef puppet) {
    return editorSignature(captureEditorSignatureInput(std::move(puppet)));
}
void settleDepthRefresh(Task task) {
    const auto start=std::chrono::steady_clock::now();
    for(;;) {
        bool pending=false;
        task->runOnMainThread([&]{commands::depth::bone::ngFlushDepthBoneEffectivePivotDirty();commands::depth::bone::ngFlushDepthBoneDirty();
            pending=commands::depth::bone::ngHasPendingDepthBoneEffectivePivotRefresh()||commands::depth::bone::ngHasPendingDepthBoneRefresh();});
        if(!pending)return;
        enforceNative(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now()-start).count()<300,"Native depth refresh did not settle before checkpoint",420);
        contracts::ngRigCheckpoint(task);
    }
}
}
