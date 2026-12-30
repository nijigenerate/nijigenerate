#include "detail/native_stage.hpp"
#include "native_stage.hpp"
#include "geometry.hpp"
#include "detail/registered.hpp"
#include "review.hpp"
#include "detail/evidence.hpp"
#include "detail/welding_overlap.hpp"
#include <algorithm>
#include <cmath>
#include <map>
#include <vector>
#include <nijigenerate/project.hpp>
#include <nijigenerate/core/math/homogeneous.hpp>
#include <nijigenerate/actions/node_hierarchy_actions.hpp>
#include <nijigenerate/core/actionstack.hpp>

namespace nijigenerate::autorig::deterministic::native_detail {
using namespace evidence::detail;
using namespace review;
Json weldShoulders(Json state, Task task) {
    const auto weldKind = compat::RetainedString::fromStaticLiteral("weld");
    auto pairs = get(state, "shoulder_pairs", core::settings::SettingsJsonArray{}).sourceArrayValue().duplicate();
    for (auto pair : get(state, "surface_pairs", core::settings::SettingsJsonArray{}).sourceArrayValue()) pairs.append(pair);
    // Two painted sheets overlap in XY all the way to the head. Weld
    // only where their fitted surfaces also meet in depth. A lining or
    // a tuft on the same surface retains the full shared attachment.
    struct EarDepth {
        compat::Slice<double> xs,ys,z,m;
        double at(Point2 p) const {
            const auto x=p[0]-m[2],y=p[1]-m[5],det=m[0]*m[4]-m[1]*m[3];
            return registered::detail::sample(xs,ys,z,{(m[4]*x-m[1]*y)/det,(m[0]*y-m[3]*x)/det});
        }
    };
    std::map<std::uint32_t,EarDepth> earDepths;
    for (const auto& t:indexNative(state,"targets").sourceArrayValue()) {
        if (!t.sourceObjectRef().if_contains("pinna_attachment")) continue;
        earDepths.emplace(uuid(indexNative(t,"part")),EarDepth{ngRigNumbers(indexNative(t,"xs")),
            ngRigNumbers(indexNative(t,"ys")),ngRigNumbers(indexNative(t,"depth_model_units")),
            ngRigNumbers(indexNative(t,"parent_to_root"))});
    }
    core::settings::SettingsJsonArray outsideScope;
    NativeIntegerMap<std::uint32_t, bool> crossing;
    if (task->targetScope() || task->eligibleTargets()) {
        // The existing algorithm refines both ends before creating links. A
        // crossing edge would also change vertex correspondence for other edges.
        for (const auto& pair : pairs) {
            if (!indexNative(pair, "matching").as_bool()) continue;
            const auto src = uuid(indexNative(pair, "source")), dst = uuid(indexNative(pair, "target"));
            if (task->acceptsTarget(src) != task->acceptsTarget(dst)) {
                crossing[src] = true;
                crossing[dst] = true;
            }
        }
        bool expanded;
        do {
            expanded = false;
            for (const auto& pair : pairs) {
                if (!indexNative(pair, "matching").as_bool()) continue;
                const auto src = uuid(indexNative(pair, "source")), dst = uuid(indexNative(pair, "target"));
                if (crossing.contains(src) == crossing.contains(dst)) continue;
                crossing[src] = true;
                crossing[dst] = true;
                expanded = true;
            }
        } while (expanded);
        core::settings::SettingsJsonArray selected;
        for (const auto& pair : pairs) {
            const auto src = uuid(indexNative(pair, "source")), dst = uuid(indexNative(pair, "target"));
            if (get(pair, "status", "").as_string().view() == "applied_readback_verified") {
                outsideScope.append(pair);
                if (task->acceptsTarget(src) && task->acceptsTarget(dst))
                    task->recordUnit({{src, dst}, framework::AutoRigTaskState::NotApplicable,
                        "The verified Welding is already present"});
                continue;
            }
            if ((!task->targetScope() && !indexNative(pair, "matching").as_bool()) ||
                (task->acceptsTarget(src) && task->acceptsTarget(dst) && !crossing.contains(src))) selected.append(pair);
            else {
                outsideScope.append(pair);
                if (indexNative(pair, "matching").as_bool() && (task->acceptsTarget(src) || task->acceptsTarget(dst)))
                    task->recordUnit({{src, dst}, framework::AutoRigTaskState::Blocked,
                        "Welding requires the complete shared seam"});
            }
        }
        pairs = std::move(selected);
    }
    core::settings::SettingsJsonArray operations;
    auto settings = reviewSettings(task);
    for (auto pair : pairs) operations.append(objectEvidence({
        {stringLiteralEvidence("id"), core::settings::SettingsString(ngRigReviewOperationId(weldKind, pair))},
        {stringLiteralEvidence("enabled"), ngRigReviewEnabled(settings, ngRigReviewOperationId(weldKind, pair))},
        {stringLiteralEvidence("plan"), ngRigReviewCompact(pair)}}));
    task->previewJson("review-operations", operations);
    const auto overlapBounds = [](Json pair) -> std::optional<std::array<float, 4>> {
        if (const auto region=pair.sourceObjectRef().if_contains("seam_region")) {
            const auto box = ngRigNumbers(*region);
            return std::array<float, 4>{float(box[0]), float(box[1]), float(box[2]), float(box[3])};
        }
        if (get(pair, "upper_arm_length", Json{}).is_null()) return std::nullopt;
        const auto origin = ngRigNumbers(indexNative(pair, "origin"));
        const auto radius = .30 * ngRigNumber(indexNative(pair, "upper_arm_length"));
        return std::array<float, 4>{float(origin[0]-radius), float(origin[1]-radius),
            float(origin[0]+radius), float(origin[1]+radius)};
    };
    using seam_detail::WeldingOverlap;
    std::vector<std::optional<WeldingOverlap>> seams(pairs.size());
    std::map<std::uint32_t, std::vector<nicxlive::core::math::Vec2>> rootVerticesByPart;
    const auto preparePair = [&](std::size_t i) {
        auto& pair = pairs[i];
        if (!ngRigReviewEnabled(settings, ngRigReviewOperationId(weldKind, pair))) {
            assignNative(pair, "status", "disabled_by_user"); return false;
        }
        if (!indexNative(pair, "matching").as_bool()) {
            assignNative(pair, "status", "not_matching"); return false;
        }
        ngRigCheckpoint(task);
        bool changed = false;
        task->runOnMainThread([&] {
            auto puppet = project::incActivePuppet();
            auto source = std::dynamic_pointer_cast<nicxlive::core::nodes::Part>(puppet->findNodeById(uuid(indexNative(pair, "source"))));
            auto target = std::dynamic_pointer_cast<nicxlive::core::nodes::Part>(puppet->findNodeById(uuid(indexNative(pair, "target"))));
            enforceNative(source && target,"Shoulder welding Part disappeared",1287);
            auto originalSource = textureMapping(source), originalTarget = textureMapping(target);
            std::function<bool(seam_detail::Vec2)> region;
            if (const auto points=pair.sourceObjectRef().if_contains("rim_points")) {
                const auto radius=ngRigNumber(indexNative(pair,"rim_radius"));
                region=[rim=ngRigPoints(*points),radius](seam_detail::Vec2 vertex) {
                    return std::ranges::any_of(rim,[&](const auto p) {
                        return std::hypot(p[0]-vertex.x,p[1]-vertex.y)<=radius;
                    });
                };
            }
            // Apply the anatomical boundary before copying any vertices.
            // The medial surface belongs to the chest, even when covered
            // by an arm. Preserve the contour test on the lateral side.
            std::optional<std::array<double,4>> shoulder;
            if (const auto plane=pair.sourceObjectRef().if_contains("shoulder_plane")) {
                const auto cut=ngRigNumbers(*plane);
                shoulder=std::array<double,4>{cut[0],cut[1],cut[2],cut[3]};
                region=[cut,prior=std::move(region)](seam_detail::Vec2 v) {
                    return (v.x-cut[0])*cut[2]+(v.y-cut[1])*cut[3]>0. && (!prior || prior(v));
                };
            }
            auto prepared = seam_detail::prepareOverlap(
                source, target, puppet->root->transform().matrix(), overlapBounds(pair),
                rootVerticesByPart[source->getUUID()], rootVerticesByPart[target->getUUID()],region,shoulder);
            if (shoulder) {
                core::settings::SettingsJsonArray rim;
                for (const auto index : prepared.outerRim) rim.append(static_cast<std::uint32_t>(index));
                assignNative(pair,"outer_rim",rim);
            }
            seams[i] = prepared;
            changed = prepared.addedVertices || prepared.topologyChanged;
            if (!changed) return;
            assignNative(pair, "refined_vertices",
                ngRigUnsigned(get(pair, "refined_vertices", 0)) + prepared.addedVertices);
            auto beforeSource = textureMapping(source), beforeTarget = textureMapping(target);
            for (const auto& meshes : {std::array<Json, 2>{originalSource, beforeSource},
                std::array<Json, 2>{originalTarget, beforeTarget}}) {
                enforceNative(indexNative(meshes[1], "vertices").sourceArrayValue().size() >= indexNative(meshes[0], "vertices").sourceArrayValue().size(),"Shoulder refinement removed original vertices",1295);
                const auto before = ngRigPoints(indexNative(meshes[0], "vertices"));
                const auto after = ngRigPoints(indexNative(meshes[1], "vertices"));
                for (std::size_t i = 0; i < before.size(); ++i) {
                    enforceNative(std::hypot(before[i][0]-after[i][0], before[i][1]-after[i][1]) <= .004,
                        "Welding moved an original vertex beyond rounding tolerance", 1298);
                }
                geometry::ngRigVerifySourceUV(meshes[0], meshes[1]);
            }
            auto targets = indexNative(state, "targets").sourceArrayValue().duplicate();
            for (auto& entry : targets) for (auto part : {source, target}) if (uuid(indexNative(entry, "part")) == part->getUUID()) {
                auto original = part == source ? originalSource : originalTarget;
                enforceNative(sameTextureMapping(indexNative(entry, "mapping"), original),"Shoulder mesh changed before refinement",1305);
                assignNative(entry, "mapping", part == source ? beforeSource : beforeTarget);
                compat::Slice<Point2> world;
                for (auto p : ngRigPoints(indexNative(indexNative(entry, "mapping"), "vertices"))) world.append(toRoot(part, p[0], p[1]));
                assignNative(entry, "world", ngRigPointsJson(world));
            }
            assignNative(state, "targets", targets);
        });
        return changed;
    };
    // A mesh can receive vertices from another seam after its first pass.
    // Establish coverage on the final meshes before creating any links.
    bool refined;
    auto passes = pairs.size() + 1;
    do {
        refined = false;
        for (std::size_t i=0; i<pairs.size(); ++i)
            refined |= preparePair(i);
        enforceNative(!refined || --passes>0,"Shared Welding coordinates did not stabilize",1315);
    } while (refined);
    // The neck can extend across the shoulder seam. Insert the same samples
    // in its skin, without changing either the torso or the driving arm.
    // Contact keys later follow the final torso surface, including Welding.
    std::map<std::uint32_t,std::set<std::size_t>> shoulderEdges;
    for (std::size_t i=0;i<pairs.size();++i) if (seams[i] && !seams[i]->outerRim.empty()) {
        auto& edge=shoulderEdges[uuid(indexNative(pairs[i],"source"))];
        edge.insert(seams[i]->outerRim.begin(),seams[i]->outerRim.end());
    }
    if (!shoulderEdges.empty()) task->runOnMainThread([&] {
        const auto puppet=project::incActivePuppet();
        auto targets=indexNative(state,"targets").sourceArrayValue().duplicate();
        auto outlines=get(state,"fitted_body_outlines",core::settings::SettingsJsonArray{}).sourceArrayValue().duplicate();
        for (auto& entry : targets) {
            const auto id=uuid(indexNative(entry,"part"));
            if (!task->acceptsTarget(id) || crossing.contains(id)) continue;
            for (auto& outline : outlines) {
                if (uuid(indexNative(outline,"part"))!=id || !get(outline,"neck_skin",false).as_bool()) continue;
                const auto bodyId=uuid(indexNative(outline,"contact_surface"));
                if (!shoulderEdges.contains(bodyId)) continue;
                const auto neck=std::dynamic_pointer_cast<nicxlive::core::nodes::Part>(puppet->findNodeById(id));
                const auto body=std::dynamic_pointer_cast<nicxlive::core::nodes::Part>(puppet->findNodeById(bodyId));
                if (!neck || !body) continue;
                const auto before=textureMapping(neck);
                const auto originalBody=textureMapping(body);
                const auto& roots=rootVerticesByPart.at(bodyId);
                std::set<std::pair<float,float>> rim;
                for (auto j : shoulderEdges.at(bodyId)) rim.emplace(roots.at(j).x,roots.at(j).y);
                const auto surface=seam_detail::prepareOverlap(neck,body,puppet->root->transform().matrix(),
                    std::nullopt,rootVerticesByPart[id],rootVerticesByPart[bodyId],
                    [&](seam_detail::Vec2 p) { return rim.contains({p.x,p.y}); });
                enforceNative(sameTextureMapping(originalBody,textureMapping(body)),
                    "Neck contact changed the driving torso",__LINE__);
                if (surface.addedVertices || surface.topologyChanged) {
                    const auto after=textureMapping(neck);
                    geometry::ngRigVerifySourceUV(before,after);
                    assignNative(entry,"mapping",after);
                    compat::Slice<Point2> world;
                    for (auto p : ngRigPoints(indexNative(after,"vertices"))) world.append(toRoot(neck,p[0],p[1]));
                    assignNative(entry,"world",ngRigPointsJson(world));
                }
                core::settings::SettingsJsonArray joins;
                for (std::size_t i=0;i<surface.indices.size();++i) if (surface.indices[i]>=0) {
                    joins.append(static_cast<std::uint32_t>(i));
                    joins.append(static_cast<std::uint32_t>(surface.indices[i]));
                }
                if (!joins.empty()) assignNative(outline,"neck_contact_pairs",joins);
            }
        }
        assignNative(state,"targets",targets);
        assignNative(state,"fitted_body_outlines",outlines);
    });
    // Welding reads a peer's vertices during its own update. On a three-way
    // seam the panel can otherwise see its jacket before the jacket follows
    // the sleeve. Use the same driver at exactly the shared vertices, without
    // creating any additional overlap in the artwork.
    std::multimap<std::uint32_t,std::size_t> sleeves;
    for (std::size_t i=0;i<pairs.size();++i)
        if (seams[i] && get(pairs[i],"sleeve_join",false).as_bool())
            sleeves.emplace(uuid(indexNative(pairs[i],"source")),i);
    std::map<std::pair<std::uint32_t,std::uint32_t>,WeldingOverlap> shared;
    std::vector<std::size_t> order,layers;
    for (std::size_t i=0;i<pairs.size();++i) {
        const auto& pair=pairs[i];
        if (get(pair,"layer_join",false).as_bool()) {
            layers.push_back(i);
            continue;
        }
        order.push_back(i);
        if (!seams[i] || stringGet(pair,"kind","")!="garment_attachment" ||
                get(pair,"sleeve_join",false).as_bool()) continue;
        const auto panel=uuid(indexNative(pair,"source"));
        const auto [first,last]=sleeves.equal_range(uuid(indexNative(pair,"target")));
        for (auto it=first;it!=last;++it) {
            const auto sleeve=uuid(indexNative(pairs[it->second],"target"));
            const auto& via=seams[it->second]->indices;
            auto& indices=seams[i]->indices;
            for (std::size_t n=0;n<indices.size();++n) {
                const auto j=indices[n];
                if (j<0 || static_cast<std::size_t>(j)>=via.size() || via[j]<0) continue;
                auto& direct=shared[{panel,sleeve}].indices;
                if (direct.size()<indices.size()) direct.resize(indices.size(),-1);
                enforceNative(direct[n]<0 || direct[n]==via[j],"Conflicting garment seam drivers",__LINE__);
                direct[n]=via[j];
                indices[n]=-1;
            }
        }
    }
    for (auto& [parts,seam] : shared) {
        Json pair=core::settings::SettingsJsonObject{};
        assignNative(pair,"kind","garment_attachment");
        assignNative(pair,"source",parts.first);
        assignNative(pair,"target",parts.second);
        assignNative(pair,"matching",true);
        assignNative(pair,"shared_join",true);
        order.push_back(pairs.size());
        pairs.append(pair);
        seams.emplace_back(std::move(seam));
    }
    // Layer joins may only consume vertices left free by the primary seams.
    order.insert(order.end(),layers.begin(),layers.end());
    // Finish every shared mesh edit before predicting or creating any link.
    for (const auto i : order) {
        auto& pair=pairs[i];
        if (!seams[i]) continue;
        ngRigCheckpoint(task);
        compat::Slice<std::ptrdiff_t> indices;
        std::size_t count = 0;
        task->runOnMainThread([&] {
            auto puppet = project::incActivePuppet();
            auto source = std::dynamic_pointer_cast<nicxlive::core::nodes::Part>(puppet->findNodeById(uuid(indexNative(pair, "source"))));
            auto target = std::dynamic_pointer_cast<nicxlive::core::nodes::Part>(puppet->findNodeById(uuid(indexNative(pair, "target"))));
            enforceNative(source && target, "Welding Part disappeared", 1326);
            enforceNative(seams[i].has_value(), "Missing Welding vertex correspondence", 1334);
            indices = seams[i]->indices.duplicate();
            indices.resize(source->getVertices().size(), -1);
            if (get(pair,"layer_join",false).as_bool()) {
                // A panel already held by its jacket keeps that driver.
                // Join the edge only at vertices still free on the hood.
                for (const auto& link : source->weldedLinks) {
                    if (link.weight!=0.f || link.targetUUID==target->getUUID()) continue;
                    for (std::size_t n=0;n<indices.size() && n<link.indices.size();++n)
                        if (link.indices[n]>=0) indices[n]=-1;
                }
            }
            const auto beforeSource = textureMapping(source), beforeTarget = textureMapping(target);
            const auto src = ngRigPoints(indexNative(beforeSource, "vertices"));
            const auto dst = ngRigPoints(indexNative(beforeTarget, "vertices"));
            const auto sa=earDepths.find(source->getUUID()),sb=earDepths.find(target->getUUID());
            if (stringGet(pair,"kind","")=="layered_ear" && !get(pair,"manual",false).as_bool() &&
                sa!=earDepths.end() && sb!=earDepths.end()) {
                const double tolerance=.1*ngRigNumber(indexNative(pair,"contour_tolerance"));
                for (std::size_t n=0;n<indices.size();++n) if (indices[n]>=0) {
                    const auto p=toRoot(source,src[n][0],src[n][1]);
                    if (std::abs(sa->second.at(p)-sb->second.at(p))>tolerance) indices[n]=-1;
                }
            }
            compat::Slice<std::ptrdiff_t> reverse;
            reverse.resize(dst.size(), -1);
            for (std::size_t i = 0; i < indices.size(); ++i) {
                const auto j=indices[i];
                if (j < 0) continue;
                enforceNative(static_cast<std::size_t>(j)<reverse.size() && reverse[j]<0,
                    "Welding overlap is not one-to-one", 1341);
                reverse[j]=static_cast<std::ptrdiff_t>(i);
                const auto a = toRoot(source, src[i][0], src[i][1]);
                const auto b = toRoot(target, dst[j][0], dst[j][1]);
                enforceNative(std::hypot(a[0]-b[0], a[1]-b[1]) <= .0021,
                    "Welding overlap vertices do not coincide", 1344);
                ++count;
            }
            if (count == 0) return;
            const auto retained=actions::node::Indices::retainedView(
                indices.retentionOwner(), indices.data(), indices.size());
            if (!source->isWeldedBy(target) || !target->isWeldedBy(source)) {
                core::actionstack::incActionPush(std::allocate_shared<actions::node::DrawableAddWeldingAction>(
                    nicxlive::core::d_runtime::SourceAllocator<actions::node::DrawableAddWeldingAction>{},
                    source, target, retained, 0.f));
            }
            // The generic add action finds nearby vertices for the inverse.
            // AutoRig uses the exact inverse of the verified seam correspondence.
            const auto inverse = actions::node::Indices::retainedView(
                reverse.retentionOwner(), reverse.data(), reverse.size());
            const auto change = actions::node::DrawableChangeWeldingAction::create(
                source, target, retained, 0.f, inverse);
            enforceNative(change->valid, "Could not set the Welding correspondence", __LINE__);
            core::actionstack::incActionPush(change);
            const auto otherLinks=target->weldedLinks;
            enforceNative(std::ranges::any_of(otherLinks,[&](const auto& link) {
                return link.target.lock()==source && link.weight==1.f &&
                    std::ranges::equal(link.indices,reverse);
            }), "Welding inverse differs from the shared surface", 1361);
            bool found = false;
            const auto links = source->weldedLinks;
            for (auto link : links) if (link.target.lock() == target) {
                const auto sameIndices = [&] {
                    if (link.indices.size() != indices.size()) return false;
                    for (std::size_t i = 0; i < indices.size(); ++i)
                        if (link.indices[i] != indices[i]) return false;
                    return true;
                };
                if (!sameIndices() || link.weight != 0) {
                    core::settings::SettingsJsonArray predicted, actual;
                    for (auto i : indices) predicted.append(i);
                    for (auto i : link.indices) actual.append(i);
                    task->previewJson("welding-correspondence-mismatch", objectEvidence({
                        {stringLiteralEvidence("source"), indexNative(pair, "source")}, {stringLiteralEvidence("target"), indexNative(pair, "target")},
                        {stringLiteralEvidence("predicted"), predicted}, {stringLiteralEvidence("actual"), actual},
                        {stringLiteralEvidence("source_vertices_before"), indexNative(beforeSource, "vertices").sourceArrayValue().size()},
                        {stringLiteralEvidence("source_vertices_after"), source->getVertices().size()},
                        {stringLiteralEvidence("target_vertices_before"), indexNative(beforeTarget, "vertices").sourceArrayValue().size()},
                        {stringLiteralEvidence("target_vertices_after"), target->getVertices().size()}}));
                }
                enforceNative(sameIndices() && link.weight == 0,"Native shoulder correspondence differs from prediction",1366); found = true;
            }
            enforceNative(found && textureMapping(source) == beforeSource && textureMapping(target) == beforeTarget,"Shoulder welding changed native mesh arrays or failed to create its link",1369);
        });
        if (count == 0) {
            assignNative(pair, "status", "no_shared_surface");
            continue;
        }
        core::settings::SettingsJsonArray indexValues;
        for (auto i : indices) indexValues.append(i);
        assignNative(pair, "indices", indexValues); assignNative(pair, "weight", 0.); assignNative(pair, "paired_vertices", count);
        assignNative(pair, "mesh_arrays_unchanged", true); assignNative(pair, "status", "applied_readback_verified");
        if (task->targetScope()) task->recordUnit({
            {uuid(indexNative(pair, "source")), uuid(indexNative(pair, "target"))},
            framework::AutoRigTaskState::Succeeded, {}});
    }
    for (const auto& pair : outsideScope) pairs.append(pair);
    core::settings::SettingsJsonArray shoulders, surfaces;
    for (auto pair : pairs) {
        const auto kind=get(pair,"kind","").as_string().view();
        if (kind == "layered_ear" || kind == "hip_attachment" || kind == "garment_attachment") surfaces.append(pair);
        else shoulders.append(pair);
    }
    assignNative(state, "shoulder_pairs", shoulders);
    assignNative(state, "surface_pairs", surfaces);
    return state;
}
}
