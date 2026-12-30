#include <nijigenerate/autorig/worker_model.hpp>
#include "native_stage.hpp"
#include "detail/native_stage.hpp"
#include "detail/rig_bones.hpp"
#include "geometry.hpp"
#include <nijigenerate/project.hpp>
#include <nijigenerate/commands/depth/detail/bone_fit.hpp>
#include <nijigenerate/commands/depth/detail/bone_runtime.hpp>
#include <nijigenerate/ext/nodes/exdepthbone_node.hpp>
#include <nijigenerate/ext/nodes/exdepthmapped.hpp>
#include <nijigenerate/core/typed_format.hpp>
#include <nodes/projectable.hpp>
#include <param/binding_impl.hpp>
#include <algorithm>
#include <cmath>
#include <set>
#include <vector>

namespace nijigenerate::autorig::deterministic::native_detail {
using namespace evidence::detail;
namespace {
template<class... Keys> Json field(const Json& value, std::string_view key, Keys... keys) {
    auto result = value.sourceIndexValue(key);
    if constexpr (sizeof...(keys)) return field(result, keys...);
    else return result;
}
Json absentArray() { return core::settings::SettingsJsonArray{}; }
using DeformationBinding = nicxlive::core::param::DeformationParameterBinding;
using ValueBinding = nicxlive::core::param::ValueParameterBinding;
using Vec2u = nicxlive::core::param::Vec2u;
using Points = compat::Slice<contracts::Point2>;
struct GridSample {
    compat::RetainedString parameter;
    Json key;
    Points points;
};
core::settings::SettingsString exceptionMessage(const compat::ThrowableException& error) {
    return core::settings::SettingsString(error.msg);
}
bool influenceRulesEqual(const ext::nodes::ExDepthInfluenceRule& left,
        const ext::nodes::ExDepthInfluenceRule& right) {
    if (left.maxInfluences != right.maxInfluences || left.radiusScale != right.radiusScale ||
            left.minimumRadius != right.minimumRadius || left.falloff != right.falloff)
        return false;
    const auto& leftMultipliers = left.multipliersByBoneUuid;
    const auto& rightMultipliers = right.multipliersByBoneUuid;
    if (leftMultipliers.size() != rightMultipliers.size()) return false;
    if (leftMultipliers.entries().identity() == rightMultipliers.entries().identity()) return true;
    for (const auto& [bone, multiplier] : leftMultipliers.entries()) {
        const auto other = rightMultipliers.find(bone);
        if (!other || multiplier != *other) return false;
    }
    return true;
}
}

Json verifyRig(Json state, Json program, Task task) {
    enforceNative(field(state, "program_sha256").as_string() == field(program, "content_sha256").as_string(),"Rig program ownership mismatch",1609);
    core::settings::SettingsJsonArray localPoses, findings, gridFindings, orientationFindings;
    if (state.sourceObjectRef().if_contains("rig_exclusions")) {
        const auto exclusionCheck = evidence::ngRigVerifyExclusions(state, program);
        for (auto violation : exclusionCheck.sourceIndexValue("violations").sourceArrayValue())
            findings.append(objectEvidence({{stringLiteralEvidence("check"), "rig_exclusion"},
                {stringLiteralEvidence("detail"), violation}}));
    }
    std::size_t boneCount = 0, keyCount = 0, intermediateCount = 0;
    const bool humanoid = stringGet(state, "kind", "humanoid") == "humanoid";
    std::vector<std::uint8_t> signatureInput;
    auto sourceFrames = verifySourceFrames(state, task, true);
    for (auto check : sourceFrames.sourceArrayValue())
        if (const auto error = check.sourceObjectRef().if_contains("error"))
            findings.append(objectEvidence({{stringLiteralEvidence("part"),field(check,"part")},
                {stringLiteralEvidence("check"),"source_uv"}, {stringLiteralEvidence("message"),*error}}));
    task->runOnMainThread([&] {
        auto puppet = project::incActivePuppet();
        signatureInput = captureEditorSignatureInput(puppet);
        auto root = std::dynamic_pointer_cast<ext::nodes::ExDepthRigRoot>(
            puppet->findNodeById(uuid(field(state, "rigRoot"))));
        enforceNative(bool(root),"Saved DepthRigRoot is missing",1619);
        if (const auto exclusions = state.sourceObjectRef().if_contains("rig_exclusions")) {
            std::set<std::uint32_t> generatedGrids;
            for (auto target : field(state, "targets").sourceArrayValue())
                generatedGrids.insert(uuid(field(target, "grid")));
            for (auto source : get(state, "source_group_grids", absentArray()).sourceArrayValue())
                generatedGrids.insert(uuid(field(source, "grid")));
            for (auto part : field(*exclusions, "parts").sourceArrayValue()) {
                auto node = puppet->findNodeById(uuid(part));
                // Hidden source pruning may legitimately remove a source Part.
                if (!node) continue;
                for (auto parent = node->parentPtr(); parent; parent = parent->parentPtr())
                    if (generatedGrids.contains(parent->getUUID())) {
                        findings.append(objectEvidence({{stringLiteralEvidence("check"), "rig_exclusion_inheritance"},
                            {stringLiteralEvidence("part"), part}, {stringLiteralEvidence("grid"), parent->getUUID()},
                            {stringLiteralEvidence("message"), "Excluded Part inherits a generated deformation grid"}}));
                        break;
                    }
            }
        }
        boneCount = root->depthBones().size();
        enforceNative(boneCount == (humanoid ? field(program, "scaffold", "bones").sourceArrayValue().size() : 0),"Saved skeleton differs from the compiled rig kind",1620);
        if (humanoid) {
            for (auto sources = get(state, "source_group_grids", absentArray()); auto source : sources.sourceArrayValue()) {
                const auto innerIndex = root->findBindingIndex(uuid(field(source, "grid")));
                const auto surfaceIndex = root->findBindingIndex(uuid(field(source, "surface")));
                enforceNative(innerIndex >= 0 && surfaceIndex >= 0,"Saved imported group grid has no bone binding",1626);
                auto inner = readNativeArray(root->bindings,static_cast<std::size_t>(innerIndex),1627);
                auto surface = readNativeArray(root->bindings,static_cast<std::size_t>(surfaceIndex),1628);
                enforceNative(inner.sourceBoneUuids.size() == surface.sourceBoneUuids.size() &&
                    std::equal(inner.sourceBoneUuids.begin(), inner.sourceBoneUuids.end(), surface.sourceBoneUuids.begin()) &&
                    influenceRulesEqual(inner.influenceRule, surface.influenceRule),"Saved imported group grid differs from its semantic surface influence",1629);
            }
            auto originIds = field(state, "material_origins");
            for (auto definition : field(program, "hierarchy", "groups").sourceArrayValue()) {
                auto origin = puppet->findNodeById(uuid(field(originIds, nativeString(field(definition, "id")).view())));
                auto expectedParent=uuid(field(definition,"parent","node"));
                if (const auto domain=definition.sourceIndexValue("parent").sourceObjectRef().if_contains("grid_domain")) {
                    const auto support=uuid(field(definition,"parent","grid_part"));
                    expectedParent=0;
                    for (const auto& target:field(state,"targets").sourceArrayValue()) {
                        if (field(target,"domain_id")!=*domain || uuid(field(target,"part"))!=support) continue;
                        const auto parent=uuid(field(target,"grid"));
                        enforceNative(!expectedParent || expectedParent==parent,"Ambiguous attachment grid",__LINE__);
                        expectedParent=parent;
                    }
                    enforceNative(expectedParent && root->findBindingIndex(expectedParent)>=0,
                        "Head attachment requires a bone-driven grid",__LINE__);
                }
                enforceNative(origin && origin->parentPtr() && origin->parentPtr()->getUUID() == expectedParent,"Saved material origin parent differs from the semantic plan",1635);
                auto point = toAuthoredRoot(origin, 0, 0);
                auto expected = ngRigNumbers(field(definition, "origin"));
                if (!(std::abs(point[0] - readNativeArray(expected,0,1638)) < .001 &&
                    std::abs(point[1] - readNativeArray(expected,1,1638)) < .001))
                    findings.append(objectEvidence({{stringLiteralEvidence("part"),origin->getUUID()},
                        {stringLiteralEvidence("check"),"anatomical_origin"},
                        {stringLiteralEvidence("message"),"Saved material origin differs from its anatomical joint"},
                        {stringLiteralEvidence("actual"),array({point[0],point[1]})},
                        {stringLiteralEvidence("expected"),field(definition,"origin")}}));
            }
            framework::Table<bool> checked;
            const auto faceOrigin = field(program, "hierarchy", "face_origin");
            const auto faceOriginId = faceOrigin.is_null() ? 0u : uuid(faceOrigin);
            const auto shape = get(state, "shape_corrections", Json{});
            NodeRef cheekPath;
            if (shape.is_object())
                if (const auto path = shape.sourceObjectRef().if_contains("cheek_path_node"))
                    cheekPath = puppet->findNodeById(uuid(*path));
            bool pathOwnsOrigin = false;
            for (auto node = puppet->findNodeById(faceOriginId); node; node = node->parentPtr())
                if (node == cheekPath) pathOwnsOrigin = true;
            auto siblingRoots = pathOwnsOrigin
                ? field(shape, "cheek_path_sibling_roots").sourceArrayValue()
                : absentArray().sourceArrayValue();
            NodeRef siblingParent = pathOwnsOrigin ? cheekPath->parentPtr() : nullptr;
            if (shape.is_object()) {
                const auto migrated = shape.sourceObjectRef().if_contains("face_origin_sibling_roots");
                auto origin = puppet->findNodeById(faceOriginId);
                if (migrated && origin) {
                    siblingRoots = migrated->sourceArrayValue();
                    siblingParent = origin->parentPtr();
                }
            }
            const auto fittedParents=get(state,"fitted_surface_parents",core::settings::SettingsJsonObject{});
            for (auto target : field(state, "targets").sourceArrayValue()) {
                const auto domain = nativeString(field(target, "domain_id"));
                auto grid = puppet->findNodeById(uuid(field(target, "grid")));
                if (const auto* fitted=fittedParents.sourceObjectRef().if_contains(nativeNumber(grid->getUUID()).view())) {
                    enforceNative(grid->parentPtr() && grid->parentPtr()->getUUID()==uuid(*fitted),
                        "Fitted surface escaped its independent projection frame",__LINE__);
                } else if (!checked.contains(domain)) {
                    auto parent = field(program, "hierarchy", "surface_parents", domain.view());
                    const auto expectedParent = parent.sourceObjectRef().if_contains("group")
                        ? uuid(field(originIds, nativeString(field(parent, "group")).view())) : uuid(field(parent, "node"));
                    enforceNative(grid && grid->parentPtr() && grid->parentPtr()->getUUID() == expectedParent,"Saved shared surface parent differs from the semantic plan",1648);
                    checked[domain]=true;
                }
                if (nativeString(field(target, "owner")).view() == "head" && nativeString(field(target, "chart")).view() == "face") {
                    bool inherited = false;
                    for (auto cursor = puppet->findNodeById(uuid(field(target, "part"))); cursor;
                        cursor = cursor->parentPtr())
                        if (cursor->getUUID() == faceOriginId ||
                            (siblingParent && cursor->parentPtr() == siblingParent &&
                             std::ranges::any_of(siblingRoots, [&](const auto& id) {
                                return cursor->getUUID() == uuid(id);
                             }))) inherited = true;
                    enforceNative(inherited,"Facial mechanism escaped the face material origin",1656);
                }
            }
            const auto fittedJoints=get(state,"fitted_body_joints",core::settings::SettingsJsonObject{});
            const auto boneTargets = rigTargets(task,state);
            std::set<const ext::nodes::ExDepthBone*> checkedBones;
            for (auto definition : field(program, "scaffold", "bones").sourceArrayValue()) {
                const auto key = nativeString(field(definition,"id"));
                const auto tip = definition.sourceObjectRef().if_contains("tip_landmark");
                const auto tag = tip ? nativeText({"rig/bone/",nativeString(*tip).view()})
                                     : framework::Text("rig/bone/support");
                const auto bone = rigBone(root,*boneTargets,tag.view(),key.view());
                enforceNative(checkedBones.insert(bone.get()).second,"Duplicate scaffold target",1664);
                const auto parent = field(definition,"parent");
                NodeRef expectedParent = root;
                if (!parent.is_null()) expectedParent = rigBone(root,*boneTargets,{},nativeString(parent).view());
                enforceNative(bone->parentPtr() == expectedParent,"Saved scaffold parent changed",1664);
                const auto* fitted=fittedJoints.sourceObjectRef().if_contains(key.view());
                auto head = ngRigNumbers(field(fitted ? *fitted : definition, "head"));
                auto tail = ngRigNumbers(field(fitted ? *fitted : definition, "tail"));
                const std::array<double, 3> actualHead{bone->restHead.x, bone->restHead.y, bone->restHead.z};
                const std::array<double, 3> actualTail{bone->restTail.x, bone->restTail.y, bone->restTail.z};
                for (std::size_t axis = 0; axis < 3; ++axis)
                    enforceNative(std::abs(actualHead[axis] - readNativeArray(head,axis,1668)) < .001 &&
                        std::abs(actualTail[axis] - readNativeArray(tail,axis,1669)) < .001,"Saved scaffold rest pose changed",1668);
                enforceNative(std::abs(bone->restRoll - ngRigNumber(field(definition, "rest_roll"))) < 1e-6,"Saved scaffold rest roll changed",1670);
                enforceNative(bone->allowParentToTargets == field(definition, "allow_parent_to_targets").as_bool(),"Saved bone support inheritance changed",1671);
                const bool locked = field(definition,"lock_to_root").as_bool();
                enforceNative(bone->lockToRoot == locked,"Saved bone root attachment changed",1673);
                auto data = serializedJson(bone);
                if (fitted) {
                    const auto expected=ngRigNumbers(field(*fitted,"local"));
                    const auto actual=ngRigNumbers(field(data,"transform","trans"));
                    for (std::size_t axis=0;axis<3;++axis)
                        enforceNative(std::abs(actual[axis]-expected[axis])<.001,
                            "Saved bone frame differs from the fitted body",__LINE__);
                    continue;
                }
                auto expectedZ = ngRigNumber(field(definition, "pose_origin_z"));
                if (!locked && !field(definition, "parent").is_null())
                    for (auto parent : field(program, "scaffold", "bones").sourceArrayValue())
                        if (field(parent, "id") == field(definition, "parent"))
                            expectedZ -= ngRigNumber(field(parent, "pose_origin_z"));
                enforceNative(std::abs(ngRigNumber(field(data, "transform", "trans").sourceIndexValue(std::size_t(2))) - expectedZ) < .001,"Saved bone Z origin differs from the registered template",1680);
            }
            const auto roll=rigParameter(state,puppet,"Face::Roll");
            const auto neck = rigBone(root,*boneTargets,"rig/bone/head_root");
            const auto head = rigBone(root,*boneTargets,"rig/bone/head_top");
            // Check the saved neutral Node positions independently of the fit
            // report. A matching local translation alone cannot detect a bad fit.
            const auto depth = [&](const auto& bone) {
                return commands::depth::bone::detail::depthBoneNodeRestPosition(root,bone).z;
            };
            const auto collar = std::min(depth(rigBone(root,*boneTargets,"rig/bone/shoulder.L")),
                depth(rigBone(root,*boneTargets,"rig/bone/shoulder.R")));
            enforceNative(depth(neck) < collar,
                "The neck base must be behind both clavicle roots",__LINE__);
            enforceNative(std::abs(depth(head) - depth(neck)) < .001f,
                "The neutral cervical axis must have no pitch",__LINE__);
            enforceNative(bool(roll->getBinding(neck,"transform.r.z")),"Face roll must drive Neck",__LINE__);
            enforceNative(!roll->getBinding(head,"transform.r.z"),
                "Head rotation is already carried by the material origin",__LINE__);
            if (!task->targetScope()) {
                namespace bone=commands::depth::bone::detail;
                const auto origin=puppet->findNodeById(uuid(field(state,"material_origins","Head::Root")));
                enforceNative(origin && origin->parentPtr(),"Missing head attachment",__LINE__);
                const auto toRig=bone::targetToRootMatrix(root,origin->parentPtr());
                for (const auto name : {"Body::Yaw-Pitch","Body::Roll","Face::Roll"}) {
                    const auto control=rigParameter(state,puppet,name);
                    const auto tx=std::dynamic_pointer_cast<ValueBinding>(control->getBinding(origin,"transform.t.x"));
                    const auto ty=std::dynamic_pointer_cast<ValueBinding>(control->getBinding(origin,"transform.t.y"));
                    enforceNative(tx && ty,"Missing head translation keys",__LINE__);
                    for (unsigned x=0;x<control->axisPoints[0].size();++x)
                        for (unsigned y=0;y<control->axisPoints[1].size();++y) {
                            const Vec2u key{x,y};
                            auto local=origin->localTransform.translation;
                            local.x+=tx->getValue(key);
                            local.y+=ty->getValue(key);
                            const auto actual=bone::transformPoint(toRig,local);
                            const auto pose=bone::buildDepthRigRuntime(root,control,{x,y});
                            const auto expected=pose.at(head->getUUID())->worldHead;
                            enforceNative(std::hypot(actual.x-expected.x,actual.y-expected.y)<.002,
                                "Head model pivot differs from its projected bone joint",__LINE__);
                        }
                }
            }
            for (auto driver : field(program, "native_drivers").sourceArrayValue()) {
                auto parameter = rigParameter(state,puppet, nativeString(field(driver, "parameter")));
                const auto bone = rigBone(root,*boneTargets,{},nativeString(field(driver,"bone")).view());
                auto binding = std::dynamic_pointer_cast<ValueBinding>(parameter->getBinding(bone, nativeString(field(driver, "binding")).toNullableString()));
                enforceNative(bool(binding),"Saved native driver is missing",1688);
                for (auto value : field(driver, "values").sourceArrayValue()) {
                    auto point = ngRigNumbers(field(value, "key")); bool matched = false;
                    for (std::size_t y = 0, ny = parameter->axisPoints[1].size(); y < ny; ++y)
                        for (std::size_t x = 0, nx = parameter->axisPoints[0].size(); x < nx; ++x) {
                            const auto axisX=readNativeArray(parameter->axisPoints[0],x,1692);
                            const auto axisY=readNativeArray(parameter->axisPoints[1],y,1692);
                            auto actualPoint = parameter->unmapValue({axisX,axisY});
                            if (std::abs(actualPoint.x - readNativeArray(point,0,1693)) > 1e-6 ||
                                std::abs(actualPoint.y - readNativeArray(point,1,1693)) > 1e-6) continue;
                            const Vec2u index{static_cast<unsigned>(x), static_cast<unsigned>(y)};
                            const auto expected = static_cast<float>(ngRigNumber(field(value, "value")));
                            enforceNative(binding->isSet(index) && std::abs(binding->getValue(index) - expected) < 1e-6,"Saved native driver value changed",1698); matched = true;
                        }
                    enforceNative(matched,"Saved native driver axis changed",1701);
                }
            }
        }
        for (auto composites = get(state, "feature_composites", absentArray()); auto composite : composites.sourceArrayValue()) {
            auto node = std::dynamic_pointer_cast<nicxlive::core::nodes::Projectable>(
                puppet->findNodeById(uuid(field(composite, "uuid"))));
            if (node && !sameTextureMapping(textureMapping(node), field(composite, "mapping")))
                task->previewJson("composite-mesh-mismatch", objectEvidence({{stringLiteralEvidence("uuid"), field(composite, "uuid")},
                    {stringLiteralEvidence("expected"), field(composite, "mapping")}, {stringLiteralEvidence("actual"), textureMapping(node)}}));
            enforceNative(node && !node->autoResizedMesh && node->getMesh().isGrid() &&
                sameTextureMapping(textureMapping(node), field(composite, "mapping")),
                "Saved feature composite grid changed",1710);
        }
    });
    const auto snapshotSignature = editorSignature(std::move(signatureInput));
    signatureInput = {};
    NativeIntegerMap<std::uint32_t, bool> inspectedGrids;
    for (auto target : field(state, "targets").sourceArrayValue()) {
        ngRigCheckpoint(task);
        Points rest;
        compat::Slice<float> depths;
        std::vector<GridSample> samples;
        bool captured = false;
        task->runOnMainThread([&] {
            auto puppet = project::incActivePuppet();
            auto part = std::dynamic_pointer_cast<nicxlive::core::nodes::Part>(puppet->findNodeById(uuid(field(target, "part"))));
            enforceNative(bool(part),"Saved material is missing",1720);
            enforceNative(sameTextureMapping(textureMapping(part), field(target, "mapping")),
                "Saved Part geometry or UV mapping changed after meshing",1721);
            if (!humanoid) return;
            const auto gridId = uuid(field(target, "grid"));
            if (inspectedGrids.contains(gridId)) return;
            inspectedGrids[gridId]=true;
            auto grid = std::dynamic_pointer_cast<nicxlive::core::nodes::Deformable>(puppet->findNodeById(gridId));
            auto mapped = std::dynamic_pointer_cast<ext::nodes::DepthMappedNode>(grid);
            enforceNative(part && grid && mapped,"Saved material or carrier is missing",1727);
            const auto& vertices = grid->getVertices();
            depths = mapped->copyDepths();
            enforceNative(depths.size() == vertices.size(),"Saved grid depth count mismatch",1729);
            rest.resize(vertices.size());
            for (std::size_t i = 0; i < vertices.size(); ++i)
                rest[i] = contracts::Point2{vertices[i].x, vertices[i].y};
            captured = true;

            const auto appendSample = [&](compat::RetainedString name, Json key, const auto& offsets) {
                auto posed = rest.duplicate();
                for (std::size_t i = 0; i < offsets.size(); ++i) {
                    posed[i][0] += offsets[i].x;
                    posed[i][1] += offsets[i].y;
                }
                samples.push_back({std::move(name), std::move(key), std::move(posed)});
            };
            for (const auto name : std::array<compat::RetainedString,4>{
                    compat::RetainedString::fromStaticLiteral("Face::Yaw-Pitch"),
                    compat::RetainedString::fromStaticLiteral("Face::Roll"),
                    compat::RetainedString::fromStaticLiteral("Body::Yaw-Pitch"),
                    compat::RetainedString::fromStaticLiteral("Body::Roll")}) {
                auto parameter = rigParameter(state,puppet, name);
                auto binding = std::dynamic_pointer_cast<DeformationBinding>(parameter->getBinding(grid, "deform"));
                enforceNativeLazy(bool(binding),[&] { return nativeText({"Saved angle carrier binding missing: ",name.view()}); },1737);
                for (std::size_t y = 0, ny = parameter->axisPoints[1].size(); y < ny; ++y)
                    for (std::size_t x = 0, nx = parameter->axisPoints[0].size(); x < nx; ++x) {
                        const Vec2u index{static_cast<unsigned>(x), static_cast<unsigned>(y)};
                        enforceNativeLazy(binding->isSet(index),[&] { return nativeText({"Saved angle key was not baked: ",name.view()}); },1740);
                        auto offsets = binding->getValue(index).vertexOffsets;
                        enforceNative(offsets.size() == rest.size(),"Saved angle key vertex count mismatch",1742);
                        appendSample(name, array({x, y}), offsets);
                        ++keyCount;
                    }
                for (std::size_t y = 0, ny = std::max(std::size_t(1), parameter->axisPoints[1].size() - 1); y < ny; ++y)
                    for (std::size_t x = 0, nx = parameter->axisPoints[0].size() - 1; x < nx; ++x)
                        for (float fx : {.25f, .5f, .75f})
                            for (float fy : parameter->isVec2 ? std::initializer_list<float>{.25f, .5f, .75f}
                                : std::initializer_list<float>{0.f}) {
                                auto offsets = binding->interpolate({static_cast<unsigned>(x), static_cast<unsigned>(y)}, {fx, fy}).vertexOffsets;
                                enforceNative(offsets.size() == rest.size(),"Saved intermediate angle vertex count mismatch",1754);
                                appendSample(name, array({static_cast<float>(x) + fx, static_cast<float>(y) + fy}),
                                    offsets);
                                ++intermediateCount;
                            }
            }
            for (const auto& pair : std::array<std::array<compat::RetainedString, 2>, 2>{{
                {compat::RetainedString::fromStaticLiteral("Face::Yaw-Pitch"),
                    compat::RetainedString::fromStaticLiteral("Body::Yaw-Pitch")},
                {compat::RetainedString::fromStaticLiteral("Face::Roll"),
                    compat::RetainedString::fromStaticLiteral("Body::Roll")}}})
                for (float a : {-1.f, 0.f, 1.f}) for (float b : {-1.f, 0.f, 1.f}) {
                    auto posed = rest.duplicate();
                    for (std::size_t j = 0; j < pair.size(); ++j) {
                        auto parameter = rigParameter(state,puppet, pair[j]);
                        auto binding = std::dynamic_pointer_cast<DeformationBinding>(parameter->getBinding(grid, "deform"));
                        // In carrier-local coordinates a rigid parent adds no grid strain.
                        const float value = j == 0 ? a : b;
                        const auto coordinate = parameter->mapAxis(0, value);
                        std::size_t index = 0;
                        while (index + 2 < parameter->axisPoints[0].size() &&
                                coordinate > readNativeArray(parameter->axisPoints[0],index+1,1771)) ++index;
                        const auto lower=readNativeArray(parameter->axisPoints[0],index,1772);
                        const auto numerator=coordinate-lower;
                        const auto upper=readNativeArray(parameter->axisPoints[0],index+1,1773);
                        const auto repeatedLower=readNativeArray(parameter->axisPoints[0],index,1773);
                        const float fraction=numerator/(upper-repeatedLower);
                        const unsigned row = parameter->isVec2
                            ? static_cast<unsigned>(parameter->getClosestAxisPointIndex(1, parameter->mapAxis(1, 0))) : 0;
                        auto offsets = binding->interpolate({static_cast<unsigned>(index), row}, {fraction, 0}).vertexOffsets;
                        enforceNative(offsets.size() == posed.size(),"Combined angle sample vertex count mismatch",1776);
                        for (std::size_t i = 0; i < offsets.size(); ++i) {
                            posed[i][0] += offsets[i].x; posed[i][1] += offsets[i].y;
                        }
                    }
                    samples.push_back({nativeText({pair[0].view(), " + ", pair[1].view()}), array({a, b}),
                        std::move(posed)});
                    ++intermediateCount;
                }
        });
        if (!captured) continue;

        // Validate each detached grid on the worker and release it before capturing the next one.
        enforceNative(std::ranges::all_of(depths, [](float depth) { return std::isfinite(depth); }),
            "Nonfinite rig number", __LINE__);
        geometry::ngRigValidateGrid(rest, field(target, "xs").sourceArrayValue().size(), 0);
        for (const auto& sample : samples) {
            ngRigCheckpoint(task);
            // A 3D surface can turn edge-on or face away in the 2D projection.
            const auto finite = [](const auto& point) {
                return std::isfinite(point[0]) && std::isfinite(point[1]);
            };
            if (!std::ranges::all_of(sample.points, finite))
                gridFindings.append(objectEvidence({{stringLiteralEvidence("part"), field(target, "part")},
                    {stringLiteralEvidence("parameter"), core::settings::SettingsString(sample.parameter)},
                    {stringLiteralEvidence("key"), sample.key},
                    {stringLiteralEvidence("message"), "Nonfinite rig number"}}));
        }
    }
    for (auto mechanism : field(state, "controls", "mechanisms").sourceArrayValue())
        for (auto operation : field(mechanism, "operations").sourceArrayValue()) {
            ngRigCheckpoint(task);
            task->runOnMainThread([&] {
                auto puppet = project::incActivePuppet();
                auto parameter = rigParameter(state,puppet, nativeString(field(mechanism, "name")));
                auto node = puppet->findNodeById(uuid(field(operation, "part")));
                auto binding = std::dynamic_pointer_cast<DeformationBinding>(parameter->getBinding(node, "deform"));
                enforceNative(bool(binding),"Saved local control binding is missing",1795);
                for (auto key : field(operation, "keys").sourceArrayValue()) {
                    auto index = ngRigNumbers(field(key, "key"));
                    const Vec2u kp{static_cast<unsigned>(readNativeArray(index,0,1797)),
                        static_cast<unsigned>(readNativeArray(index,1,1797))};
                    enforceNative(binding->isSet(kp),"Saved local control key is missing",1798);
                    auto expected = ngRigNumbers(field(key, "offsets")); auto actual = binding->getValue(kp).vertexOffsets;
                    enforceNative(actual.size() * 2 == expected.size(),"Saved local control offsets have changed",1800);
                    for (std::size_t i = 0; i < actual.size(); ++i)
                        enforceNative(std::abs(actual[i].x - expected[i * 2]) < 1e-4 * (1 + std::abs(expected[i * 2])) &&
                            std::abs(actual[i].y - expected[i * 2 + 1]) < 1e-4 * (1 + std::abs(expected[i * 2 + 1])),"Saved local control value mismatch",1801);
                }
                auto part = std::dynamic_pointer_cast<nicxlive::core::nodes::Part>(node);
                enforceNative(bool(part),"Local control target is not a Part",1805);
                core::settings::SettingsJsonArray samples;
                for (std::size_t y = 0, ny = std::max(std::size_t(1), parameter->axisPoints[1].size() - 1); y < ny; ++y)
                    for (std::size_t x = 0, nx = parameter->axisPoints[0].size() - 1; x < nx; ++x)
                        for (float fx : {.25f, .5f, .75f})
                            for (float fy : parameter->isVec2 ? std::initializer_list<float>{.25f, .5f, .75f}
                                : std::initializer_list<float>{0.f}) {
                                auto value = binding->interpolate({static_cast<unsigned>(x), static_cast<unsigned>(y)}, {fx, fy}).vertexOffsets;
                                core::settings::SettingsJsonArray offsets;
                                for (auto p : value) { offsets.append(Json(double(p.x))); offsets.append(Json(double(p.y))); }
                                samples.append(objectEvidence({{stringLiteralEvidence("key"), array({static_cast<float>(x) + fx, static_cast<float>(y) + fy})}, {stringLiteralEvidence("offsets"), offsets}}));
                                ++intermediateCount;
                            }
                localPoses.append(objectEvidence({{stringLiteralEvidence("part"), field(operation, "part")}, {stringLiteralEvidence("parameter"), field(mechanism, "name")},
                    {stringLiteralEvidence("mapping"), textureMapping(part)}, {stringLiteralEvidence("samples"), samples}}));
            });
        }
    task->runOnMainThread([&] {
        auto puppet = project::incActivePuppet();
        for (auto headKeys = get(state, "native_head_keys", absentArray()); auto key : headKeys.sourceArrayValue()) {
            auto parameter = rigParameter(state,puppet, "Face::Yaw-Pitch");
            auto grid = puppet->findNodeById(uuid(field(key, "grid")));
            auto binding = std::dynamic_pointer_cast<DeformationBinding>(parameter->getBinding(grid, "deform"));
            auto indices = ngRigNumbers(field(key, "key")), expected = ngRigNumbers(field(key, "offsets"));
            auto actual = binding->getValue({static_cast<unsigned>(readNativeArray(indices,0,1827)),
                static_cast<unsigned>(readNativeArray(indices,1,1827))}).vertexOffsets;
            enforceNative(actual.size() * 2 == expected.size(),"Saved native head bake vertex count changed",1828);
            for (std::size_t i = 0; i < actual.size(); ++i)
                enforceNative(std::abs(actual[i].x - expected[i * 2]) < .0003 && std::abs(actual[i].y - expected[i * 2 + 1]) < .0003,"Saved native head bake changed after shape correction",1829);
        }
        if (auto feet = state.sourceObjectRef().if_contains("fixed_foot_corrections"))
            for (auto operation : field(*feet, "operations").sourceArrayValue()) {
                auto node = puppet->findNodeById(uuid(field(operation, "grid")));
                auto parameter = rigParameter(state,puppet, nativeString(field(operation, "parameter")));
                auto binding = std::dynamic_pointer_cast<DeformationBinding>(parameter->getBinding(node, "deform"));
                auto indices = ngRigNumbers(field(operation, "key")), expected = ngRigNumbers(field(operation, "values"));
                const Vec2u kp{static_cast<unsigned>(readNativeArray(indices,0,1837)),
                    static_cast<unsigned>(readNativeArray(indices,1,1837))};
                enforceNative(binding && binding->isSet(kp),"Saved fixed-foot key is missing",1838);
                auto actual = binding->getValue(kp).vertexOffsets;
                enforceNative(actual.size() * 2 == expected.size(),"Saved fixed-foot vertex count changed",1840);
                for (std::size_t i = 0; i < actual.size(); ++i)
                    enforceNative(std::abs(actual[i].x - expected[i * 2]) < .0003 && std::abs(actual[i].y - expected[i * 2 + 1]) < .0003,"Saved fixed-foot field differs from the compiled correction",1841);
            }
        auto corrections = get(state, "shape_corrections", objectEvidence({{stringLiteralEvidence("applicable"), false}}));
        if (field(corrections, "applicable").as_bool()) {
            Json unsignedReport=corrections.sourceObjectRef().duplicate(); unsignedReport.sourceObjectRef().erase("content_sha256");
            enforceNative(ngRigDigest(unsignedReport).view() == field(state, "shape_corrections_sha256").as_string().view(),"Saved shape correction report ownership mismatch",1847);
            auto parameter = rigParameter(state,puppet, "Face::Yaw-Pitch");
            if (const auto id = corrections.sourceObjectRef().if_contains("cheek_path_node")) {
                auto path = puppet->findNodeById(uuid(*id));
                enforceNative(path && path->typeId().view() == "PathDeformer",
                    "Saved cheek PathDeformer is missing", 1848);
                auto binding = parameter->getBinding(path, "deform");
                const auto count = field(corrections, "cheek_path", "keys").sourceArrayValue().size();
                enforceNative(binding && binding->getSetCount() == count,
                    "Saved cheek PathDeformer keys are incomplete", 1849);
            }
            for (auto operation : field(corrections, "operations").sourceArrayValue()) {
                bool bound = false;
                for (auto id : field(corrections, "bound_targets").sourceArrayValue())
                    if (ngRigUnsigned(id) == ngRigUnsigned(field(operation, "part"))) bound = true;
                if (!bound) continue;
                auto part = puppet->findNodeById(uuid(field(operation, "part")));
                auto binding = std::dynamic_pointer_cast<DeformationBinding>(parameter->getBinding(part, "deform"));
                auto index = ngRigNumbers(field(operation, "key")), expected = ngRigNumbers(field(operation, "values"));
                const Vec2u kp{static_cast<unsigned>(readNativeArray(index,0,1858)),
                    static_cast<unsigned>(readNativeArray(index,1,1858))};
                enforceNative(binding && binding->isSet(kp),"Saved cheek residual key is missing",1859);
                auto actual = binding->getValue(kp).vertexOffsets;
                enforceNative(actual.size() * 2 == expected.size(),"Saved cheek residual vertex count changed",1861);
                for (std::size_t i = 0; i < actual.size(); ++i)
                    enforceNative(std::abs(actual[i].x - expected[i * 2]) < .0003 && std::abs(actual[i].y - expected[i * 2 + 1]) < .0003,"Saved cheek residual value changed",1862);
            }
        }
        auto attachmentPairs = get(state, "shoulder_pairs", absentArray()).sourceArrayValue().duplicate();
        for (auto pair : get(state, "surface_pairs", absentArray()).sourceArrayValue()) attachmentPairs.append(pair);
        for (auto pair : attachmentPairs) {
            if (stringGet(pair,"kind")=="hip_attachment" &&
                stringGet(pair,"status")!="applied_readback_verified" && stringGet(pair,"status")!="disabled_by_user")
                findings.append(objectEvidence({{stringLiteralEvidence("part"),field(pair,"source")},
                    {stringLiteralEvidence("check"),"hip_attachment"},
                    {stringLiteralEvidence("message"),"Detected hip attachment has no verified Welding correspondence"}}));
            if (stringGet(pair,"kind")=="layered_ear" &&
                stringGet(pair,"status")!="applied_readback_verified" && stringGet(pair,"status")!="disabled_by_user")
                findings.append(objectEvidence({{stringLiteralEvidence("part"),field(pair,"source")},
                    {stringLiteralEvidence("check"),"layered_surface_attachment"},
                    {stringLiteralEvidence("message"),"Detected layered ear has no verified Welding correspondence"}}));
            if (stringGet(pair, "status") != "applied_readback_verified") continue;
            auto source = std::dynamic_pointer_cast<nicxlive::core::nodes::Part>(puppet->findNodeById(uuid(field(pair, "source"))));
            auto target = std::dynamic_pointer_cast<nicxlive::core::nodes::Part>(puppet->findNodeById(uuid(field(pair, "target"))));
            enforceNative(source && target,"Saved shoulder link Part is missing",1870);
            if (stringGet(pair,"kind")=="layered_ear") {
                std::size_t driven=0,shared=0;
                const auto identities = get(state,"physics_identities",core::settings::SettingsJsonObject{});
                for (const auto& member : identities.sourceObjectRef()) {
                    const auto parameter = puppet->findParameter(uuid(field(member.value(),"parameter")));
                    enforceNative(bool(parameter),"Saved physics parameter is missing",__LINE__);
                    const bool a=bool(parameter->getBinding(source,"deform"));
                    const bool b=bool(parameter->getBinding(target,"deform"));
                    driven+=a||b;shared+=a&&b;
                }
                if (driven && (driven!=1 || shared!=1))
                    findings.append(objectEvidence({{stringLiteralEvidence("part"),field(pair,"source")},
                        {stringLiteralEvidence("check"),"layered_surface_physics"},
                        {stringLiteralEvidence("message"),"Joined ear surfaces do not share exactly one physics driver"}}));
            }
            bool found = false;
            const auto links=source->weldedLinks;
            for (auto link : links) if (link.target.lock() == target) {
                auto expected = ngRigNumbers(field(pair, "indices"));
                enforceNativeLazy(link.indices.size() == expected.size() && link.weight == 0,[&] {
                    const std::array<core::translation::TypedFormatArgument, 5> args{
                        core::translation::ngFormatArgument(source->getUUID()), core::translation::ngFormatArgument(target->getUUID()),
                        core::translation::ngFormatArgument(expected.size()), core::translation::ngFormatArgument(link.indices.size()),
                        core::translation::ngFormatArgument(link.weight)};
                    return core::translation::ngFormatTyped(
                        "Saved shoulder link has changed: source=%s target=%s expected_vertices=%s actual_vertices=%s weight=%s",args);
                },1874);
                for (std::size_t i = 0; i < link.indices.size(); ++i)
                    enforceNative(link.indices[i] == expected[i],"Saved shoulder correspondence has changed",1878);
                found = true;
            }
            enforceNative(found,"Saved shoulder welding link is missing",1881);
        }
        signatureInput = captureEditorSignatureInput(puppet);
    });
    enforceNative(editorSignature(std::move(signatureInput)) == snapshotSignature,
        "Model changed during saved rig snapshots", 1883);
    signatureInput = {};
    for (auto finding : gridFindings) findings.append(finding);
    for (auto local : localPoses) for (auto sample : field(local, "samples").sourceArrayValue()) {
        ngRigCheckpoint(task);
        try {
            const double ratio = [&] {
                const auto vertices = ngRigPoints(field(local, "mapping", "vertices"));
                const auto triangles = field(local, "mapping", "triangles");
                const auto offsets = ngRigNumbers(field(sample, "offsets"));
                return geometry::ngRigTriangleMinimumRatio(vertices, triangles, offsets);
            }();
            if (ratio < .002)
                orientationFindings.append(objectEvidence({
                    {stringLiteralEvidence("part"), field(local, "part")},
                    {stringLiteralEvidence("parameter"), field(local, "parameter")},
                    {stringLiteralEvidence("key"), field(sample, "key")},
                    {stringLiteralEvidence("min_area_ratio"), ratio}}));
        } catch (const std::bad_alloc&) { throw; }
        catch (const compat::ThrowableException& error) {
            findings.append(objectEvidence({{stringLiteralEvidence("part"), field(local, "part")}, {stringLiteralEvidence("parameter"), field(local, "parameter")},
                {stringLiteralEvidence("key"), field(sample, "key")}, {stringLiteralEvidence("message"), exceptionMessage(error)}}));
        }
    }
    auto report = objectEvidence({{stringLiteralEvidence("schema_version"), "rig-saved-validation-d/1"}, {stringLiteralEvidence("passed"), findings.empty()},
        {stringLiteralEvidence("bones"), boneCount}, {stringLiteralEvidence("baked_keys"), keyCount}, {stringLiteralEvidence("intermediate_samples"), intermediateCount},
        {stringLiteralEvidence("numerical_findings"), findings},
        {stringLiteralEvidence("orientation_findings"), orientationFindings},
        {stringLiteralEvidence("source_sha256"), field(state, "source_sha256")},
        {stringLiteralEvidence("source_uv_readback"), sourceFrames}, {stringLiteralEvidence("readback_verified"), true},
        {stringLiteralEvidence("program_sha256"), field(program, "content_sha256")}, {stringLiteralEvidence("model_sha256"), field(state, "model_sha256")},
        {stringLiteralEvidence("visual_review_required"), true}});
    // Viewport rendering requires the committed project and the UI's camera.
    if (state.sourceObjectRef().if_contains("neutral_render")) ngFinishRigEdit();
    auto renders = renderValidation(state, task); assignNative(report, "renders", renders);
    if (field(renders, "applicable").as_bool() && !field(renders, "neutral_passed").as_bool())
        findings.append(objectEvidence({{stringLiteralEvidence("message"), "Neutral render differs from the source"}}));
    assignNative(report, "passed", findings.empty()); assignNative(report, "numerical_findings", findings);
    if (!findings.empty() || !orientationFindings.empty()) task->previewJson("validation-findings", report);
    return report;
}
}
