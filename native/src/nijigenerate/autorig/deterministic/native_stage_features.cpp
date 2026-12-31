#include "detail/native_stage.hpp"
#include "native_stage.hpp"
#include "detail/evidence.hpp"
#include "controls_mouth_limits.hpp"
#include "registered.hpp"
#include <nijigenerate/core/math/source_matrix_inverse.hpp>
#include <nijigenerate/project.hpp>
#include <nijigenerate/commands/node/node_commands.hpp>
#include <nodes/projectable.hpp>
#include <cmath>
#include <algorithm>

namespace nijigenerate::autorig::deterministic::native_detail {
using namespace evidence::detail;
namespace {
// The aperture and any one-piece outline scale about the observed midline.
// Allow for asymmetric artwork as well as the translation of separate lips.
Point2 mouthTravel(const Json& state, bool hasFace) {
    Point2 tangent{1.,0.};
    if (hasFace) {
        const auto landmarks = registered::ngRigFacialLandmarks(state);
        const auto a = landmarks.find("mouth_r"), b = landmarks.find("mouth_l");
        if (a != landmarks.end() && b != landmarks.end()) {
            const double dx = b->second[0]-a->second[0], dy = b->second[1]-a->second[1];
            const double length = std::hypot(dx,dy);
            if (length > 0.) tangent = {dx/length,dy/length};
        }
    }
    compat::Slice<Point2> aperture, outline;
    for (const auto material : state.sourceIndexValue("materials").sourceArrayValue()) {
        if (material.sourceIndexValue("static").as_bool()) continue;
        const auto role = stringGet(material,"feature");
        if (role == "mouth" || role == "mouth_outline")
            (role == "mouth" ? aperture : outline).append(ngRigPoints(indexNative(material,"cloud")));
    }
    if (aperture.empty()) aperture = outline;
    if (aperture.empty()) return {};
    const Point2 normal{-tangent[1],tangent[0]};
    const auto along = [](Point2 p, Point2 axis) { return p[0]*axis[0]+p[1]*axis[1]; };
    compat::Slice<double> xs, ys;
    for (const auto p : aperture) {
        xs.append(along(p,tangent));
        ys.append(along(p,normal));
    }
    const double width = quantile(xs,.99)-quantile(xs,.01);
    if (width <= 0.) return {};
    const double mid = quantile(ys,.5), low = quantile(ys,0.), high = quantile(ys,1.);
    const double height = std::max(high-low,.01*width);
    double reach = std::max(high-mid,mid-low);
    for (const auto p : outline) reach = std::max(reach,std::abs(along(p,normal)-mid));
    const double travel = width * (controls_detail::mouthOpeningTravel * std::max(1.,2.*reach/height)
        + controls_detail::mouthExpressionTravel);
    return {normal[0]*travel,normal[1]*travel};
}
}
Json prepareFeatureComposites(Json state, Json program, Task task) {
    framework::Table<compat::Slice<std::uint32_t>> groups;
    NativeIntegerMap<std::uint32_t, bool> mouthParts;
    bool hasFace = false;
    NativeIntegerMap<std::uint64_t, framework::Text> sides;
    for (auto carrier : program.sourceIndexValue("carriers").sourceArrayValue()) {
        const auto key = ngRigUnsigned(carrier.sourceIndexValue("part"));
        const auto value = carrier.sourceIndexValue("side").as_string().retainedString();
        sides[key]=value;
    }
    for (auto material : state.sourceIndexValue("materials").sourceArrayValue()) {
        if (material.sourceIndexValue("static").as_bool()) continue;
        const auto feature=ngRigString(material,stringLiteralEvidence("feature"),stringLiteralEvidence(""));
        hasFace |= stringGet(material,"role") == "face";
        if (feature.view().starts_with("mouth")) {
            mouthParts[uuid(material.sourceIndexValue("uuid"))] = true;
            groups[compat::RetainedString::fromStaticLiteral("Mouth")].append(uuid(material.sourceIndexValue("uuid")));
        } else if (feature.view()=="sclera"||feature.view()=="iris"||feature.view()=="upper"||feature.view()=="lower"||
            feature.view()=="corner"||feature.view()=="fold")
            groups[nativeText({"Eye::",readNativeMap(sides,ngRigUnsigned(
                material.sourceIndexValue("uuid")),748).view()})].append(uuid(material.sourceIndexValue("uuid")));
    }
    core::settings::SettingsJsonArray composites;
    NativeIntegerMap<std::uint32_t, bool> meshed;
    for (auto [name, ids] : groups) {
        if (const auto eligible = task->eligibleTargets(); eligible &&
            std::ranges::any_of(ids, [&](const auto id) { return !eligible->contains(id); })) {
            task->recordUnit({{ids.begin(), ids.end()}, framework::AutoRigTaskState::Blocked,
                "Feature composite lacks a validated mechanism member"});
            continue;
        }
        if (const auto scope = task->targetScope()) {
            bool selected = false, outside = false;
            for (const auto id : ids) {
                selected |= scope->contains(id);
                outside |= !scope->contains(id);
            }
            if (!selected) continue;
            if (outside) {
                task->recordUnit({{ids.begin(), ids.end()}, framework::AutoRigTaskState::Blocked,
                    "Feature composite includes targets outside the selected scope"});
                continue;
            }
            bool shared = false;
            task->runOnMainThread([&] {
                const auto puppet = project::incActivePuppet();
                for (auto id : ids) {
                    const auto part = puppet->findNodeById(id);
                    if (!part) { shared = true; continue; }
                    for (auto parent = part->parentPtr(); parent && parent != puppet->root; parent = parent->parentPtr())
                        if (parent->typeId() == "DynamicComposite") {
                            shared |= !scope->contains(parent->getUUID());
                            for (const auto& parameter : puppet->parameters)
                                shared |= bool(parameter->getBinding(parent, "deform"));
                        }
                }
            });
            if (shared) {
                task->recordUnit({{ids.begin(), ids.end()}, framework::AutoRigTaskState::Blocked,
                    "Existing composite must be included in the selected scope"});
                continue;
            }
        }
        const bool mouth = !ids.empty() && mouthParts.contains(ids[0]);
        const auto travel = mouth ? mouthTravel(state,hasFace) : Point2{};
        compat::Slice<std::uint32_t> targets;
        task->runOnMainThread([&] {
            auto puppet = project::incActivePuppet();
            NativeIntegerMap<std::uint32_t, compat::Slice<std::uint32_t>> partitions;
            for (auto id : ids) {
                const auto part = puppet->findNodeById(id);
                NodeRef surface;
                for (auto parent = part->parentPtr(); parent && parent != puppet->root; parent = parent->parentPtr())
                    if (parent->typeId() == "Composite" || parent->typeId() == "DynamicComposite")
                        surface = parent;
                // A feature may span several parents, for example when lashes
                // and the clipped iris live in different PSD groups.
                if (!surface) partitions[part->parentPtr()->getUUID()].append(id);
                else if (surface->typeId() == "DynamicComposite") targets.append(surface->getUUID());
            }
            for (auto [parentId, parts] : partitions) {
                auto parent = puppet->findNodeById(parentId);
                using namespace commands::node::node;
                auto composite = createSourceNode(
                    [&] {
                        return createNativeObject<AddNodeCommandT<true>>(compat::RetainedString::fromStaticLiteral("DynamicComposite"),
                            compat::RetainedString::fromStaticLiteral("::Mechanism"));
                    },
                    [&] {
                        return editorContext({parent});
                    });
                composite->setName(nativeText({name.view(),"::Composite"}).toNullableString());
                compat::Slice<NodeRef> selected;
                for (auto id : parts) selected.append(puppet->findNodeById(id));
                commandSource(
                    [&] {
                        return createNativeObject<MoveNodeCommand>(composite, 0, true);
                    },
                    [&] {
                        return editorContext(selected);
                    });
                targets.append(composite->getUUID());
            }
            puppet->root->build(); puppet->update();
        });
        for (auto id : targets) {
            if (meshed.contains(id)) continue;
            ngRigCheckpoint(task);
            task->runOnMainThread([&] {
                auto composite = std::dynamic_pointer_cast<nicxlive::core::nodes::Projectable>(
                    project::incActivePuppet()->findNodeById(id));
                enforceNative(bool(composite), "Missing feature composite", 807);
                // The auto-sized target already covers its children at neutral.
                // Subdivide it in local space; transient GPU alpha is not input art.
                if (composite->autoResizedMesh) composite->createSimpleMesh();
                const auto& source = composite->getMesh();
                enforceNative(!source.vertices.empty(), "Feature composite has no neutral extent", 808);
                auto lo = source.vertices.at(0), hi = lo;
                for (const auto p : source.vertices) {
                    lo.x = std::min(lo.x, p.x); lo.y = std::min(lo.y, p.y);
                    hi.x = std::max(hi.x, p.x); hi.y = std::max(hi.y, p.y);
                }
                enforceNative(hi.x > lo.x && hi.y > lo.y, "Feature composite extent is degenerate", 809);
                if (mouth && composite->autoResizedMesh) {
                    // Fix the projection grid only after allowing for the full
                    // opening and expression envelope in its own local axes.
                    const auto direction = core::math::source_matrix::inverse(composite->transform().matrix())
                        * composite->puppetRef()->root->transform().matrix();
                    const auto margin = [&](int axis) {
                        return static_cast<float>(std::ceil(std::abs(
                            direction[axis][0]*travel[0]+direction[axis][1]*travel[1])));
                    };
                    const auto x = margin(0), y = margin(1);
                    lo.x -= x; hi.x += x;
                    lo.y -= y; hi.y += y;
                }
                nicxlive::core::nodes::MeshData mesh;
                mesh.origin = source.origin;
                mesh.gridAxes.resize(2);
                constexpr unsigned segments = 10;
                for (unsigned i = 0; i <= segments; ++i) {
                    const auto t = static_cast<float>(i) / segments;
                    mesh.gridAxes[0].push_back(std::lerp(lo.y, hi.y, t));
                    mesh.gridAxes[1].push_back(std::lerp(lo.x, hi.x, t));
                }
                enforceNative(mesh.regenerateGrid(), "Feature grid could not be generated", 810);
                composite->autoResizedMesh = false;
                composite->normalizeUV(&mesh);
                composite->rebuffer(mesh);
                enforceNative(!composite->autoResizedMesh && composite->getMesh().isGrid(),
                    "Feature composite did not retain a fixed grid", 811);
                core::settings::SettingsJsonArray parts;
                for (auto part : ids)
                    for (auto parent = project::incActivePuppet()->findNodeById(part)->parentPtr();
                         parent; parent = parent->parentPtr())
                        if (parent == composite) {
                            parts.append(Json(part));
                            break;
                        }
                composites.append(objectEvidence({{stringLiteralEvidence("uuid"), id}, {stringLiteralEvidence("name"),core::settings::SettingsString(name)}, {stringLiteralEvidence("parts"), Json(parts)},
                    {stringLiteralEvidence("mapping"), textureMapping(composite)}, {stringLiteralEvidence("segments"), segments}}));
            });
            meshed[id]=true;
        }
        if (task->targetScope())
            task->recordUnit({{ids.begin(), ids.end()}, framework::AutoRigTaskState::Succeeded, {}});
    }
    if (task->targetScope() && state.sourceObjectRef().if_contains("feature_composites")) {
        auto previous = state.sourceIndexValue("feature_composites").sourceArrayValue();
        for (const auto& existing : previous)
            if (!meshed.contains(uuid(indexNative(existing, "uuid")))) composites.append(existing);
    }
    state.sourceIndexAssignSlot(compat::RetainedString::fromStaticLiteral("feature_composites")) = Json(composites);
    state.sourceIndexAssignSlot(compat::RetainedString::fromStaticLiteral("composite_source_uv_readback")) = verifySourceFrames(state, task);
    return state;
}
}
