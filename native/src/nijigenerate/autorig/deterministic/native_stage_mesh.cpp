#include <nijigenerate/commands/node/mask_commands.hpp>
#include "detail/native_stage.hpp"
#include "native_stage.hpp"
#include "detail/evidence.hpp"
#include <nijigenerate/project.hpp>
#include <nijigenerate/actions/package.hpp>
#include <nijigenerate/commands/automesh/dynamic.hpp>
#include <nijigenerate/viewport/vertex/automesh/grid.hpp>
#include <nodes/part.hpp>
#include <algorithm>
#include <cmath>
#include <limits>

namespace nijigenerate::autorig::deterministic::native_detail {
using namespace evidence::detail;
namespace {
Json frame(const nicxlive::core::math::Transform& transform) {
    return array({transform.translation.x, transform.translation.y, transform.translation.z,
        transform.rotation.x, transform.rotation.y, transform.rotation.z, transform.scale.x, transform.scale.y});
}
template<class T> Json values(const T& source) {
    core::settings::SettingsJsonArray result;
    for (auto value : source) result.append(Json(value));
    return result;
}
}
Json meshParts(Json state, Json program, Task task,
    const std::shared_ptr<actions::AsyncGroupAction>& owner) {
    struct MeshGroup {
        compat::Slice<std::uint32_t> ids;
        float spacing{std::numeric_limits<float>::quiet_NaN()};
        float divisions{std::numeric_limits<float>::quiet_NaN()};
        float expansionLimit{1.f};
        compat::Slice<float> scales;
    };
    framework::Table<MeshGroup> groups;
    NativeIntegerMap<std::uint32_t, Json> beforeFrames;
    compat::Slice<std::uint32_t> neckShadowParts;
    float bodyDivisions = 12.f;
    for (const auto& carrier : indexNative(program,"carriers").sourceArrayValue()) {
        if (stringGet(carrier,"reference_component","")!="face") continue;
        for (const auto axis : {"xs","ys"})
            bodyDivisions = std::max(bodyDivisions,float(indexNative(carrier,axis).sourceArrayValue().size()-1));
    }
    core::settings::SettingsJsonArray unavailable;
    const auto failPart = [&](std::uint32_t id, framework::Text message, framework::AutoRigTaskState status) {
        unavailable.append(id);
        task->recordUnit({{id}, status, std::move(message)});
    };
    task->runOnMainThread([&] {
        NativeIntegerMap<std::uint32_t, bool> welded;
        if (task->targetScope()) {
            const auto gather = [&](auto&& self, const NodeRef& node) -> void {
                if (auto part = std::dynamic_pointer_cast<nicxlive::core::nodes::Part>(node))
                    for (const auto& link : part->weldedLinks) if (auto peer = link.target.lock()) {
                        welded[part->getUUID()] = true;
                        welded[peer->getUUID()] = true;
                    }
                for (auto child : node->childrenList()) self(self, child);
            };
            gather(gather, project::incActivePuppet()->root);
        }
        NativeIntegerMap<std::uint32_t,std::uint32_t> shadingReceivers;
        for (const auto& material : indexNative(state,"materials").sourceArrayValue())
            if (stringGet(material,"semantic_source","")=="translucent_face_shading")
                shadingReceivers[uuid(indexNative(material,"uuid"))]=uuid(indexNative(material,"support_part"));
        for (auto carrier : program.sourceIndexValue("carriers").sourceArrayValue()) {
            const auto id = uuid(carrier.sourceIndexValue("part"));
            if (!task->acceptsTarget(id)) continue;
            auto part = std::dynamic_pointer_cast<nicxlive::core::nodes::Part>(
                project::incActivePuppet()->findNodeById(id));
            if (!part || !part->textures[0]) {
                failPart(id, "Mesh Part or texture is unavailable", framework::AutoRigTaskState::Blocked);
                continue;
            }
            auto texture = part->textures[0];
            if (task->targetScope()) {
                const auto puppet = project::incActivePuppet();
                const bool bound = std::ranges::any_of(puppet->parameters, [&](const auto& parameter) {
                    return bool(parameter->getBinding(part, "deform"));
                });
                if (bound || welded.contains(id) || !part->childrenList().empty()) {
                    failPart(id, "The mesh is referenced by deformation or Welding",
                        framework::AutoRigTaskState::Blocked);
                    continue;
                }
            }
            if (shadingReceivers.contains(id) && part->masks.empty()) {
                const auto host=std::dynamic_pointer_cast<nicxlive::core::nodes::Drawable>(
                    project::incActivePuppet()->findNodeById(shadingReceivers[id]));
                enforceNative(bool(host),"Face shading receiver is unavailable",__LINE__);
                commandSource([&] { return createNativeObject<commands::node::mask::AddMaskCommand>(
                    host,nicxlive::core::nodes::MaskingMode::Mask); },[&] { return editorContext({part}); });
            }
            beforeFrames[id] = frame(part->localTransform);
            // Drawing overlapping triangles on a Multiply layer applies the
            // shadow twice. A rectangular grid covers the soft alpha once.
            if (nativeString(carrier.sourceIndexValue("role")).view() == "neck" &&
                part->blendMode == nicxlive::core::nodes::BlendMode::Multiply) {
                neckShadowParts.append(id);
                continue;
            }
            const auto widthForSpacing = texture->width();
            const auto heightForSpacing = texture->height();
            const bool head = stringGet(carrier,"owner","")=="head";
            const float divisions = head ? 12.f : bodyDivisions;
            const float spacing = std::min(10.0f, std::max(1.0f,
                static_cast<float>(std::max(widthForSpacing, heightForSpacing)) / divisions));
            // Keep a two-texel sampling margin around body artwork. The coverage
            // pass still adds points wherever the resampled contour misses alpha.
            const float meanSize = std::max(1.f, (float(widthForSpacing) + float(heightForSpacing)) * .5f);
            const float expansionLimit = head ? 1.f : 2.f / meanSize;
            compat::Slice<float> scales{.5f, 0.f};
            if (stringGet(carrier,"owner","")=="torso" && stringGet(carrier,"role","")=="torso" &&
                stringGet(carrier,"chart","")=="body") {
                // Sample the torso interior at the same pitch as its outline.
                // The contour-to-centre distance spans half the part.
                const auto rings=static_cast<unsigned>(std::ceil(divisions*.5f));
                scales.resize(0);
                for (auto ring=rings;ring>0;--ring) scales.append(float(ring-1)/float(rings));
            }
            const auto configuration = objectEvidence({{stringLiteralEvidence("spacing"), spacing},
                {stringLiteralEvidence("divisions"), divisions}, {stringLiteralEvidence("scales"), values(scales)},
                {stringLiteralEvidence("expansion_limit"), expansionLimit}});
            const auto key = ngRigDigest(configuration).retainedString();
            if (auto existing = groups.find(key); existing != groups.end()) existing->second.ids.append(part->getUUID());
            else groups.try_emplace(key, MeshGroup{{part->getUUID()}, spacing, divisions, expansionLimit, scales});
        }
    });
    core::settings::SettingsJsonArray configurations;
    const auto applyMesh = [&]<class Processor>(const compat::Slice<std::uint32_t>& ids,
        std::shared_ptr<Processor> processor) {
        ngRigCheckpoint(task);
        std::shared_ptr<commands::CommandResult> result;
        compat::SharedDelegate<bool()> canceled = [task] { return task->isCanceled(); };
        task->runOnMainThread([&] {
            compat::Slice<NodeRef> parts;
            for (auto id : ids) parts.append(project::incActivePuppet()->findNodeById(id));
            using Apply = commands::automesh::dynamic::ApplyAutoMeshPT<Processor>;
            result = commandSource(
                [&] {
                    return createNativeObject<Apply>(processor, canceled);
                },
                [&] {
                    return editorContext(parts);
                });
        });
        result = result->waitForCompletion();
        enforceNativeLazy(result->succeeded,[&] { return result->message; },680);
        task->runOnMainThread([&] {
            for (const auto id : ids) {
                auto part = project::incActivePuppet()->findNodeById(id);
                enforceNative(beforeFrames[id] == frame(part->localTransform),
                    "Part AutoMesh changed the source coordinate frame",690);
            }
        });
    };
    const auto tryBatch = [&](const compat::Slice<std::uint32_t>& ids, auto makeProcessor) {
        const auto attempt = [&](const compat::Slice<std::uint32_t>& batch) -> framework::Text {
            actions::AsyncGroupAction::Savepoint saved;
            task->runOnMainThread([&] { saved = owner->savepoint(); });
            try {
                applyMesh(batch, makeProcessor());
                return {};
            } catch (const compat::ThrowableException& error) {
                ngRigCheckpoint(task);
                task->runOnMainThread([&] { owner->rollbackTo(saved); });
                return error.msg;
            }
        };
        compat::Slice<std::uint32_t> applied;
        const auto batchError = attempt(ids);
        if (batchError.empty()) applied = ids;
        else for (const auto id : ids) {
            const auto error = ids.size() > 1 ? attempt({id}) : batchError;
            if (error.empty()) applied.append(id);
            else failPart(id, error, framework::AutoRigTaskState::Failed);
        }
        for (const auto id : applied) task->recordUnit({{id}, framework::AutoRigTaskState::Succeeded, {}});
        return applied;
    };
    for (auto [key, group] : groups) {
        const auto applied = tryBatch(group.ids, [&] {
            return std::shared_ptr<viewport::vertex::automesh::optimum::OptimumAutoMeshProcessor>(
                createNativeObject<RigPartMeshProcessor>(group.spacing, group.divisions, group.scales, group.expansionLimit));
        });
        if (applied.empty()) continue;
        configurations.append(objectEvidence({{stringLiteralEvidence("parts"), values(applied)}, {stringLiteralEvidence("min_distance"), group.spacing},
            {stringLiteralEvidence("div_per_part"), group.divisions}, {stringLiteralEvidence("scales"), values(group.scales)},
            {stringLiteralEvidence("expansion_limit"), group.expansionLimit}}));
    }
    if (!neckShadowParts.empty()) {
        const auto applied = tryBatch(neckShadowParts, [bodyDivisions] {
            auto processor = createNativeObject<viewport::vertex::automesh::grid::GridAutoMeshProcessor>();
            processor->xSegments = static_cast<unsigned>(bodyDivisions);
            processor->ySegments = static_cast<unsigned>(bodyDivisions);
            processor->ngPostParamWrite(compat::RetainedString::fromStaticLiteral("x_segments"));
            return processor;
        });
        if (!applied.empty()) configurations.append(objectEvidence({{stringLiteralEvidence("parts"), values(applied)},
            {stringLiteralEvidence("processor"), "Grid"}}));
    }
    if (!unavailable.empty() && !task->targetScope())
        assignNative(state, "unmeshed_parts", unavailable);
    state.sourceIndexAssignSlot(compat::RetainedString::fromStaticLiteral("part_mesh_generation")) = Json(configurations);
    return state;
}
}
