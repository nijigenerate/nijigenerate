#include "detail/native_stage.hpp"
#include "detail/draw_scope.hpp"
#include "detail/hair_surface.hpp"
#include "native_grid_scales.hpp"
#include "registered.hpp"
#include <nijigenerate/project.hpp>
#include <nijigenerate/commands/node/node_commands.hpp>
#include <nijigenerate/commands/depth/bone_commands.hpp>
#include <nijigenerate/commands/depth/map_commands.hpp>
#include <nijigenerate/commands/inspector/node_commands.hpp>
#include <nijigenerate/commands/automesh/dynamic.hpp>
#include <nijigenerate/core/math/source_matrix_inverse.hpp>
#include <nijigenerate/compat/json_stringify.hpp>
#include <nodes/composite.hpp>
#include <nodes/grid_deformer.hpp>
#include <map>
#include <numeric>
#include <set>
namespace nijigenerate::autorig::deterministic::native_detail {
using namespace evidence::detail;
using JsonArray = core::settings::SettingsJsonArray;
using namespace commands::node::node;
using namespace commands::depth::bone;
using namespace commands::inspector::apply_node;
using commands::depth::map::SetDepthsCommand;
using Matrix=nicxlive::core::math::Mat4;
namespace {
std::array<float,4> mul(const Matrix& m,std::array<float,4> p) {
    std::array<float,4> out{};
    for(std::size_t c=0;c<4;++c)for(std::size_t r=0;r<4;++r)
        out[r]=nicxlive::core::math::detail::inmathAccumulate(out[r],
            nicxlive::core::math::detail::inmathProduct(m[r][c],p[c]));
    return out;
}
std::shared_ptr<commands::Context> inspectorContext(NodeRef node) {
    auto context=editorContext({node});
    context->inspectors({panels::inspector::ngCreateInspector<NodeApplyInspector>(
        panels::inspector::Selection<nicxlive::core::nodes::Node>{node},panels::inspector::ModelEditSubMode::Layout)});
    return context;
}
template<class C,class Value> void property(NodeRef node,Value makeValue) {
    auto context=inspectorContext(node);
    auto action=createNativeObject<C>();action->value=makeValue();commandSource(
        [&] {
            return action;
        },
        [&] {
            return context;
        });
}
void setFrame(NodeRef node,Matrix matrix) {
    auto local=core::math::source_matrix::inverse(node->parentPtr()->transform().matrix())*matrix;
    auto x=mul(local,{1,0,0,0}),y=mul(local,{0,1,0,0}),p=mul(local,{0,0,0,1});
    float sx=std::sqrt(x[0]*x[0]+x[1]*x[1]),sy=std::sqrt(y[0]*y[0]+y[1]*y[1]);
    enforceNative(sx>0&&sy>0&&std::abs(x[0]*y[0]+x[1]*y[1])<=1e-4*sx*sy,"Material hierarchy requires an unsupported shear",952);
    if(x[0]*y[1]-x[1]*y[0]<0)sy=-sy;
    auto context=inspectorContext(node);
    auto scaleX=createNativeObject<ScaleXCommand>();scaleX->value=sx;commandSource(
        [&] {
            return scaleX;
        },
        [&] {
            return context;
        });
    auto scaleY=createNativeObject<ScaleYCommand>();scaleY->value=sy;commandSource(
        [&] {
            return scaleY;
        },
        [&] {
            return context;
        });
    auto rotation=createNativeObject<RotationZCommand>();rotation->value=static_cast<float>(
        std::atan2(static_cast<double>(x[1]),static_cast<double>(x[0])));commandSource(
            [&] {
                return rotation;
            },
            [&] {
                return context;
            });
    auto tx=createNativeObject<TranslationXCommand>();tx->value=p[0];commandSource(
        [&] {
            return tx;
        },
        [&] {
            return context;
        });
    auto ty=createNativeObject<TranslationYCommand>();ty->value=p[1];commandSource(
        [&] {
            return ty;
        },
        [&] {
            return context;
        });
    auto tz=createNativeObject<TranslationZCommand>();tz->value=p[2];commandSource(
        [&] {
            return tz;
        },
        [&] {
            return context;
        });
    node->transformChanged();
}
void movePreservingFrame(NodeRef unit,NodeRef parent) {
    auto world=unit->transform().matrix();const float absoluteSort=unit->zSortNoOffset();
    commandSource(
        [&] {
            return createNativeObject<MoveNodeCommand>(parent,parent->children.size(),true);
        },
        [&] {
            return editorContext({unit});
        });
    setFrame(unit,world);
    const auto parentSort=parent->zSortNoOffset();
    property<ZSortCommand>(unit,[&] { return absoluteSort-parentSort; });
}
Json scopeOf(NodeRef node) {
    NativeVector<std::uint32_t> ids;
    for(auto p=node->parentPtr();p;p=p->parentPtr())if(p->typeId().find("Composite")!=std::string::npos)ids.insert(ids.begin(),p->getUUID());
    JsonArray out;for(auto id:ids)out.append(id);return out;
}

void orderPinnaFronts(const PuppetRef& puppet,const Json& state,const Json& program) {
    const auto* fronts=program.sourceObjectRef().if_contains("pinna_front_parts");
    if (!fronts || fronts->sourceArrayValue().empty()) return;
    const auto cap=uuid(indexNative(indexNative(program,"rear_hair_surface"),"part"));
    std::set<std::uint32_t> ears;
    for (const auto& id : fronts->sourceArrayValue()) ears.insert(uuid(id));
    std::map<std::uint32_t,std::uint32_t> receivers;
    const auto materials=indexNative(state,"materials").sourceArrayValue();
    for (const auto& m : materials)
        if (const auto* receiver=m.sourceObjectRef().if_contains("receiver"))
            receivers[uuid(indexNative(m,"uuid"))]=uuid(*receiver);

    std::vector<std::vector<NodeRef>> forward,back,paths;
    for (const auto& m : materials) {
        const auto id=uuid(indexNative(m,"uuid"));
        auto part=puppet->findNodeById(id);
        if (!part) continue;
        const auto& path=paths.emplace_back(drawPath(part));
        auto receiver=id;
        for (std::size_t i=0;i<receivers.size() && receivers.contains(receiver);++i)
            receiver=receivers.at(receiver);
        if (ears.contains(receiver)) forward.push_back(path);
        if (receiver==cap) back.push_back(path);
    }
    struct Move {NodeRef node; std::vector<NodeRef> scope; float boundary;};
    std::vector<Move> moves;
    for (const auto& f : forward) for (const auto& b : back) {
        const auto [ear,hair]=std::mismatch(f.begin(),f.end(),b.begin(),b.end());
        if (ear==f.end() || hair==b.end()) continue;
        const float boundary=(*hair)->zSortNoOffset();
        if ((*ear)->zSortNoOffset()<boundary) continue;
        auto move=std::ranges::find(moves,*ear,&Move::node);
        if (move==moves.end()) moves.push_back({*ear,{f.begin(),ear},boundary});
        else move->boundary=std::min(move->boundary,boundary);
    }
    // Insert into the gap directly in front of the scalp. Processing the
    // nearer layers first preserves left/right and clipping-layer order.
    std::stable_sort(moves.begin(),moves.end(),[](const Move& a,const Move& b) {
        return a.node->zSortNoOffset()<b.node->zSortNoOffset();
    });
    for (const auto& move : moves) {
        float nearest=-INFINITY;
        for (const auto& path : paths) {
            if (path.size()<=move.scope.size() || !std::ranges::equal(move.scope,
                std::span(path).first(move.scope.size()))) continue;
            const float z=path[move.scope.size()]->zSortNoOffset();
            if (z<move.boundary) nearest=std::max(nearest,z);
        }
        const float wanted=std::isfinite(nearest) ? std::midpoint(nearest,move.boundary) : move.boundary-1.f;
        property<ZSortCommand>(move.node,[&] {return move.node->relZSort()+(wanted-move.node->zSortNoOffset());});
        enforceNative(move.node->zSortNoOffset()<move.boundary,"Ear front must draw over the scalp",__LINE__);
    }
}
template<class Values> Json valuesJson(const Values& values) {JsonArray out;for(auto v:values)out.append(v);return out;}

// A nested grid samples its parent in pre-process, before it deforms its
// own children. A post-process face grid would reach the nested grid late.
bool feedsNestedGrid(const NodeRef& parent) {
    for (const auto& child : parent->childrenList()) {
        if (child->childrenList().empty()) continue;
        if (std::dynamic_pointer_cast<nicxlive::core::nodes::GridDeformer>(child)) return true;
        if (child->mustPropagate() && feedsNestedGrid(child)) return true;
    }
    return false;
}
}
Json buildRig(Json state,Json program,Task task) {
    Json result=state;const bool humanoid=stringGet(program,"kind","humanoid")=="humanoid";
    std::optional<hair_surface::Shell> hairShell;
    if (const auto shell=program.sourceObjectRef().if_contains("front_hair_shell"))
        hairShell=hair_surface::decode(*shell);
    NativeIntegerMap<std::uint32_t,Json> registeredFaceFields;
    for (const auto carrier : indexNative(program,"carriers").sourceArrayValue())
        if (stringGet(carrier,"reference_component","")=="face")
            registeredFaceFields[uuid(indexNative(carrier,"part"))]=carrier;
    const auto sampledSurface=[&](const Json& target, compat::Slice<Point2> world, double scale) {
        compat::Slice<double> depth;
        const auto face=registeredFaceFields.find(uuid(indexNative(target,"part")));
        if (face!=registeredFaceFields.end()) {
            // After AutoMesh, the working target holds the generated axes.
            // Sample the original registered field with its matching axes.
            const auto& field=face->second;
            const auto frame=ngRigNumbers(indexNative(field,"parent_to_root"));
            const double determinant=frame[0]*frame[4]-frame[1]*frame[3];
            enforceNative(std::abs(determinant)>1e-10,"Singular face depth frame",1096);
            compat::Slice<Point2> samples;
            for (const auto p : world) {
                const double x=p[0]-frame[2], y=p[1]-frame[5];
                samples.append(Point2{(frame[4]*x-frame[1]*y)/determinant,
                    (frame[0]*y-frame[3]*x)/determinant});
            }
            depth=registered::ngRigSampleRegisteredDepth(ngRigNumbers(indexNative(field,"xs")),
                ngRigNumbers(indexNative(field,"ys")),ngRigNumbers(indexNative(field,"depth_model_units")),samples);
            for (auto& value : depth) value/=scale;
            return depth;
        }
        if (!hairShell) return depth;
        if (const auto data=target.sourceObjectRef().if_contains("hair_side_shell")) {
            const auto layer=hair_surface::SideLayer::decode(*data);
            for (const auto p : world) depth.append(layer.depth(*hairShell,p)/scale);
            return depth;
        }
        const auto gap=target.sourceObjectRef().if_contains("hair_shell_offset");
        if (!gap) return depth;
        const double offset=ngRigNumber(*gap);
        for (const auto p : world) depth.append((hairShell->depth(p,true)+offset)/scale);
        return depth;
    };
    task->runOnMainThread([&] {
        auto puppet=project::incActivePuppet();
        auto root=createSourceNode(
            [&] {
                return createNativeObject<AddNodeCommandT<true>>(compat::RetainedString::fromStaticLiteral("DepthRigRoot"),
                    compat::RetainedString::fromStaticLiteral("::AutoRig"));
            },
            [&] {
                return editorContext({puppet->root});
            });
        root->setName(nicxlive::core::common::NullableString::fromStaticLiteral("AutoRig::DepthRig"));
        if(humanoid) {
            NativeVector<std::uint32_t> hosted;
            auto hierarchy=indexNative(program,"hierarchy");
            for(auto definition:indexNative(hierarchy,"groups").sourceArrayValue())
                if(auto node=indexNative(definition,"parent").sourceObjectRef().if_contains("node"))hosted.push_back(uuid(*node));
            for(auto parents=indexNative(hierarchy,"surface_parents");auto member:parents.sourceObjectRef())
                if(auto node=member.value().sourceObjectRef().if_contains("node"))hosted.push_back(uuid(*node));
            if(!indexNative(hierarchy,"face_origin").is_null())hosted.push_back(uuid(indexNative(hierarchy,"face_origin")));
            JsonArray converted;
            for(auto units=indexNative(hierarchy,"render_units");auto member:units.sourceObjectRef())for(auto unitId:member.value().sourceArrayValue()) {
                auto unit=puppet->findNodeById(uuid(unitId));if(!unit||unit->typeId()!="DynamicComposite")continue;
                bool contains=false;
                for(auto origin:hosted)for(auto cursor=puppet->findNodeById(origin);cursor;cursor=cursor->parentPtr())
                    if(cursor==unit)contains=true;
                if(!contains)continue;
                auto before=serializedJson(unit);
                auto composite=std::dynamic_pointer_cast<nicxlive::core::nodes::Composite>(
                    createSourceNode(
                        [&] {
                            return createNativeObject<ConvertToCommandT<true>>(compat::RetainedString::fromStaticLiteral("Composite"));
                        },
                        [&] {
                            return editorContext({unit});
                        }));
                enforceNative(composite&&composite->getUUID()==uuid(unitId)&&composite->propagateMeshGroup,"Origin composite did not preserve identity and propagate deformation",904);
                auto after=serializedJson(composite);
                for(auto key:{"blend_mode","opacity","masks"})enforceNativeLazy(get(before,key)==get(after,key),[&] { return nativeText({"Origin composite conversion changed ",key}); },908);
                converted.append(unitId);
            }
            assignNative(state,"origin_composites",converted);
        }
        framework::Table<NodeRef> bones,origins,domainGrids;
        framework::Table<double> poseOrigins;
        if(humanoid)for(auto bone:indexNative(indexNative(program,"scaffold"),"bones").sourceArrayValue()) {
            auto add=createNativeObject<AddDepthBoneCommand>();
            add->parent=indexNative(bone,"parent").is_null()?root:readNativeMap(bones,nativeString(indexNative(bone,"parent")),918);
            add->boneId=nativeString(indexNative(bone,"id"));add->restHead=nativeNumbers(indexNative(bone,"head"));
            add->restTail=nativeNumbers(indexNative(bone,"tail"));add->restRoll=static_cast<float>(ngRigNumber(indexNative(bone,"rest_roll")));
            auto created=createSourceNode(
                [&] {
                    return add;
                },
                [&] {
                    return editorContext();
                });bones[nativeString(indexNative(bone,"id"))]=created;
            auto inheritance=createNativeObject<SetDepthBoneConstraintCommand>();inheritance->bone=created;
            inheritance->constraint=compat::ngJsonStringify(objectEvidence({{stringLiteralEvidence("allowParentToTargets"),indexNative(bone,"allow_parent_to_targets")}}));
            commandSource(
                [&] {
                    return inheritance;
                },
                [&] {
                    return editorContext();
                });
            if(indexNative(bone,"lock_to_root").as_bool())property<LockToRootCommand>(created,[] { return true; });
            if(auto pose=bone.sourceObjectRef().if_contains("pose_origin_z")) {
                const auto absolute=ngRigNumber(*pose);
                const auto parentZ=indexNative(bone,"parent").is_null()||indexNative(bone,"lock_to_root").as_bool()?0.:
                    readNativeMap(poseOrigins,nativeString(indexNative(bone,"parent")),933);
                property<TranslationZCommand>(created,[&] { return static_cast<float>(absolute-parentZ); });
                poseOrigins[nativeString(indexNative(bone,"id"))]=absolute;
            }
        }
        if(humanoid) {auto parameters=createNativeObject<AddStandardDepthParametersCommand>(indexNative(program,"native_drivers"));
            parameters->root=root;commandSource(
                [&] {
                    return parameters;
                },
                [&] {
                    return editorContext();
                });}
        if(humanoid)for(auto definition:indexNative(indexNative(program,"hierarchy"),"groups").sourceArrayValue()) {
            auto parent=puppet->findNodeById(uuid(indexNative(indexNative(definition,"parent"),"node")));
            enforceNative(bool(parent),"Material origin parent disappeared",974);
            auto origin=createSourceNode(
                [&] {
                    return createNativeObject<AddNodeCommandT<true>>(compat::RetainedString::fromStaticLiteral("Node"),
                        compat::RetainedString::fromStaticLiteral("::AutoRig"));
                },
                [&] {
                    return editorContext({parent});
                });
            origin->setName(nativeString(indexNative(definition,"id")).toNullableString());auto p=ngRigNumbers(indexNative(definition,"origin"));
            const auto originMatrix=puppet->root->transform().matrix();
            const auto originX=static_cast<float>(readNativeArray(p,0,978));
            const auto originY=static_cast<float>(readNativeArray(p,1,978));
            setFrame(origin,originMatrix*Matrix::translation(originX,originY,0));
            origins[nativeString(indexNative(definition,"id"))]=origin;
        }
        JsonArray targets;
        for(auto carrier:indexNative(program,"carriers").sourceArrayValue()) {
            auto part=puppet->findNodeById(uuid(indexNative(carrier,"part")));enforceNative(bool(part),"Rig part disappeared",984);
            Json target=carrier.sourceObjectRef().duplicate();
            if(humanoid) {
                auto id=nativeString(indexNative(carrier,"domain_id"));NodeRef grid;
                if(auto found=domainGrids.find(id);found!=domainGrids.end())grid=found->second;
                else {
                    auto selector=indexNative(indexNative(indexNative(program,"hierarchy"),"surface_parents"),id.view());
                    auto parent=selector.sourceObjectRef().if_contains("group")?readNativeMap(origins,nativeString(indexNative(selector,"group")),992):
                        puppet->findNodeById(uuid(indexNative(selector,"node")));
                    enforceNative(bool(parent),"Semantic surface parent disappeared",994);
                    grid=createSourceNode(
                        [&] {
                            return createNativeObject<AddNodeCommandT<true>>(compat::RetainedString::fromStaticLiteral("GridDeformer"),
                                compat::RetainedString::fromStaticLiteral("::AutoRig"));
                        },
                        [&] {
                            return editorContext({parent});
                        });
                    grid->setName(nativeText({"AutoRig::",id.view()}).toNullableString());auto frame=ngRigNumbers(indexNative(carrier,"parent_to_root"));
                    const auto gridRootMatrix=puppet->root->transform().matrix();
                    const auto frameX=static_cast<float>(readNativeArray(frame,2,998));
                    const auto frameY=static_cast<float>(readNativeArray(frame,5,998));
                    setFrame(grid,gridRootMatrix*Matrix::translation(frameX,frameY,0));
                    for(auto bone:indexNative(carrier,"bones").sourceArrayValue()) {auto add=createNativeObject<AddDepthBoneSourceCommand>();
                        add->root=root;add->target=grid;add->bone=readNativeMap(bones,nativeString(bone),1000);commandSource(
                            [&] {
                                return add;
                            },
                            [&] {
                                return editorContext();
                            });}
                    if(auto rule=carrier.sourceObjectRef().if_contains("bone_influence_rule")) {
                        auto apply=createNativeObject<SetDepthBoneInfluenceRuleCommand>();apply->root=root;apply->target=grid;
                        apply->rule=compat::ngJsonStringify(*rule);commandSource(
                            [&] {
                                return apply;
                            },
                            [&] {
                                return editorContext();
                            });
                    }
                    domainGrids[id]=grid;
                    for(auto unitId:indexNative(indexNative(indexNative(program,"hierarchy"),"render_units"),id.view()).sourceArrayValue()) {
                        auto unit=puppet->findNodeById(uuid(unitId));enforceNative(bool(unit),"Semantic render unit disappeared",1010);movePreservingFrame(unit,grid);
                    }
                    if (program.sourceObjectRef().if_contains("head_fitted_surface") &&
                        stringGet(carrier,"reference_component","")=="face") {
                        auto faceGrid=std::dynamic_pointer_cast<nicxlive::core::nodes::GridDeformer>(grid);
                        faceGrid->switchDynamic(!feedsNestedGrid(grid));
                    }
                }
                assignNative(target,"grid",grid->getUUID());
                assignNative(target,"grid_dynamic",std::dynamic_pointer_cast<nicxlive::core::nodes::GridDeformer>(grid)->dynamic);
            }
            assignNative(target,"mapping",textureMapping(std::dynamic_pointer_cast<nicxlive::core::nodes::Part>(part)));
            compat::Slice<Point2> world;for(auto p:ngRigPoints(indexNative(indexNative(target,"mapping"),"vertices")))world.append(toRoot(part,p[0],p[1]));
            assignNative(target,"world",ngRigPointsJson(world));assignNative(target,"origin",pointJson(toRoot(part,0,0)));
            const auto partInverse=core::math::source_matrix::inverse(part->transform().matrix());
            const auto rootMatrix=puppet->root->transform().matrix();
            const auto direction=partInverse*rootMatrix;
            auto dx=mul(direction,{1,0,0,0}),dy=mul(direction,{0,1,0,0});
            assignNative(target,"root_to_local_direction",array({dx[0],dy[0],dx[1],dy[1]}));
            assignNative(target,"absolute_zsort",static_cast<double>(part->zSortNoOffset()));
            assignNative(target,"relative_zsort",part->relZSort());assignNative(target,"composite_scope",scopeOf(part));targets.append(target);
        }
        if (humanoid) for (auto definition : indexNative(indexNative(program,"hierarchy"),"groups").sourceArrayValue()) {
            auto domain=definition.sourceIndexValue("parent").sourceObjectRef().if_contains("grid_domain");
            if (!domain) continue;
            auto grid=readNativeMap(domainGrids,nativeString(*domain),__LINE__);
            auto origin=readNativeMap(origins,nativeString(indexNative(definition,"id")),__LINE__);
            movePreservingFrame(origin,grid);
        }
        if(humanoid&&!indexNative(indexNative(program,"hierarchy"),"face_origin").is_null()) {
            auto origin=puppet->findNodeById(uuid(indexNative(indexNative(program,"hierarchy"),"face_origin")));
            NativeIntegerMap<std::uint32_t, bool> faceParts;NodeRef grid;
            for(auto carrier:indexNative(program,"carriers").sourceArrayValue())if(nativeString(indexNative(carrier,"owner")).view()=="head"&&nativeString(indexNative(carrier,"chart")).view()=="face") {
                faceParts[uuid(indexNative(carrier,"part"))]=true;grid=readNativeMap(domainGrids,nativeString(indexNative(carrier,"domain_id")),1038);
            }
            const auto movable = [&](auto&& self, NodeRef node) -> bool {
                if(node==origin||node==grid)return false;
                if(node->typeId()=="Part"&&!faceParts.contains(node->getUUID()))return false;
                for(auto childRange=node->childrenList();auto child:childRange)if(!self(self,child))return false;return true;
            };
            NativeVector<NodeRef> units;
            for(auto [id,unused]:faceParts) {
                auto part=puppet->findNodeById(id);if(part==origin)continue;auto unit=part;
                while(unit->parentPtr()&&unit->parentPtr()!=origin&&movable(movable,unit->parentPtr()))unit=unit->parentPtr();
                if(unit->parentPtr()!=origin&&std::find(units.begin(),units.end(),unit)==units.end())units.push_back(unit);
            }
            for(auto unit:units)movePreservingFrame(unit,origin);
        }
        orderPinnaFronts(puppet,state,program);
        for(auto& target:targets) {auto part=puppet->findNodeById(uuid(indexNative(target,"part")));
            assignNative(target,"absolute_zsort",static_cast<double>(part->zSortNoOffset()));
            assignNative(target,"relative_zsort",part->relZSort());assignNative(target,"composite_scope",scopeOf(part));}
        if(humanoid) {
            NativeIntegerMap<std::uint32_t,framework::Text> assigned;JsonArray sourceGrids;
            for(auto target:targets) {
                auto surface=puppet->findNodeById(uuid(indexNative(target,"grid"))),part=puppet->findNodeById(uuid(indexNative(target,"part")));
                bool reached=false;
                for(auto node=part->parentPtr();node;node=node->parentPtr()) {
                    if(node==surface){reached=true;break;}if(node->typeId()!="GridDeformer")continue;
                    auto domain=nativeString(indexNative(target,"domain_id"));
                    if(auto previous=assigned.find(node->getUUID());previous!=assigned.end()){
                        enforceNative(previous->second==domain,"Imported group grid spans incompatible semantic surfaces",1078);continue;}
                    compat::Slice<Point2> points;
                    auto deformable=std::dynamic_pointer_cast<nicxlive::core::nodes::Deformable>(node);
                    const auto sourceVertices=deformable->getVertices();
                    for(std::size_t i=0;i<sourceVertices.size();++i){auto v=sourceVertices.at(i);points.append(toRoot(node,v.x,v.y));}
                    auto xs=ngRigNumbers(indexNative(target,"xs")),ys=ngRigNumbers(indexNative(target,"ys"));
                    const auto x0=readNativeArray(xs,0,1085);
                    const auto y0=readNativeArray(ys,0,1085);
                    const auto width=readNativeArray(xs,xs.size()-1,1085)-x0;
                    const auto height=readNativeArray(ys,ys.size()-1,1085)-y0;
                    enforceNative(width>0&&height>0,"Semantic surface has degenerate bounds",1086);
                    const auto scale=ngRigNumber(indexNative(program,"native_depth_scale"));
                    auto sampled=sampledSurface(target,points,scale);
                    if (sampled.empty()) {
                        const auto frame=ngRigNumbers(indexNative(target,"parent_to_root"));
                        for (auto& point : points) {
                            point[0]-=readNativeArray(frame,2,1089);point[1]-=readNativeArray(frame,5,1089);
                        }
                        sampled=registered::ngRigSampleRegisteredDepth(xs,ys,ngRigNumbers(indexNative(target,"depth")),points);
                    }
                    auto depth=createNativeObject<SetDepthsCommand>();depth->target=node;
                    for(auto v:sampled){enforceNative(std::isfinite(v),"Imported group surface depth is nonfinite",1096);depth->depths.append(static_cast<float>(v));}
                    commandSource(
                        [&] {
                            return depth;
                        },
                        [&] {
                            return editorContext();
                        });
                    for(auto bone:indexNative(target,"bones").sourceArrayValue()) {auto add=createNativeObject<AddDepthBoneSourceCommand>();
                        add->root=root;add->target=node;add->bone=readNativeMap(bones,nativeString(bone),1103);commandSource(
                            [&] {
                                return add;
                            },
                            [&] {
                                return editorContext();
                            });}
                    assigned[node->getUUID()]=domain;sourceGrids.append(objectEvidence({{stringLiteralEvidence("grid"),node->getUUID()},{stringLiteralEvidence("surface"),indexNative(target,"grid")}}));
                }
                enforceNative(reached,"Material escaped its semantic surface",1109);
            }
            assignNative(state,"source_group_grids",sourceGrids);
        }
        // Reparented parts must not keep the old composite's offscreen matrices.
        // Invalidate emptied composites too, otherwise their cached eyes remain visible.
        const auto refreshRendering = [&](auto&& self, NodeRef node) -> void {
            for (auto children = node->childrenList(); auto child : children) self(self, child);
            if (auto part = std::dynamic_pointer_cast<nicxlive::core::nodes::Part>(node)) {
                part->clearOffscreenModelMatrix();
                part->clearOffscreenRenderMatrix();
            }
            if (auto composite = std::dynamic_pointer_cast<nicxlive::core::nodes::Projectable>(node)) {
                composite->scanParts();
                composite->notifyChange(composite, nicxlive::core::nodes::NotifyReason::AttributeChanged);
            }
        };
        refreshRendering(refreshRendering, puppet->root);
        puppet->root->build();puppet->rescanNodes();assignNative(result,"kind",core::settings::SettingsString(
            ngRigString(program,stringLiteralEvidence("kind"),stringLiteralEvidence("humanoid"))));
        Json originIds=core::settings::SettingsJsonObject{};for(auto [name,node]:origins)assignNative(originIds,name,node->getUUID());
        assignNative(result,"material_origins",originIds);assignNative(result,"rigRoot",root->getUUID());assignNative(result,"targets",targets);
        if (const auto attachment=program.sourceObjectRef().if_contains("neck_pitch_attachment"))
            assignNative(result,"neck_pitch_attachment",*attachment);
        assignNative(result,"program_sha256",indexNative(program,"content_sha256"));
    });
    // Grid processing is completed below, outside the main-thread callback.
    if(humanoid) {
        NativeIntegerMap<std::uint32_t, bool> processed;
        for(auto target:indexNative(result,"targets").sourceArrayValue()) {
            auto id=uuid(indexNative(target,"grid"));if(processed.contains(id))continue;processed[id]=true;
            using Processor=viewport::vertex::automesh::grid::GridAutoMeshProcessor;
            auto processor=createNativeObject<Processor>();processor->maskThreshold=15;processor->margin=0;
            processor->xSegments=1;processor->ySegments=1;processor->scaleX={0,1};processor->scaleY={0,1};
            auto applyGrid=[&] {
                std::shared_ptr<commands::CommandResult> applied;
                task->runOnMainThread([&] {auto grid=project::incActivePuppet()->findNodeById(id);
                    applied=commandSource(
                        [&] {
                            return createNativeObject<commands::automesh::dynamic::ApplyAutoMeshPT<Processor>>( processor,compat::SharedDelegate<bool()>{[task]{return task->isCanceled();}});
                        },
                        [&] {
                            return editorContext({grid});
                        });});
                applied=applied->waitForCompletion();enforceNativeLazy(applied->succeeded,[&] { return applied->message; },1135);
            };
            applyGrid();compat::Slice<double> boundsX,boundsY;
            task->runOnMainThread([&] {auto grid=std::dynamic_pointer_cast<nicxlive::core::nodes::GridDeformer>(
                project::incActivePuppet()->findNodeById(id));auto data=serializedJson(grid);
                boundsX=ngRigNumbers(indexNative(data,"grid_axis_x"));boundsY=ngRigNumbers(indexNative(data,"grid_axis_y"));});
            enforceNative(boundsX.size()==2&&boundsY.size()==2&&boundsX[1]>boundsX[0]&&boundsY[1]>boundsY[0],"Grid AutoMesh returned degenerate alpha bounds",1145);
            const bool headSurface = stringGet(target,"owner","") == "head";
            processor->scaleX=advanced(ngRigNumbers(indexNative(target,"xs")),boundsX,headSurface);
            processor->scaleY=advanced(ngRigNumbers(indexNative(target,"ys")),boundsY,headSurface);applyGrid();Json generated;
            task->runOnMainThread([&] {
                auto grid=std::dynamic_pointer_cast<nicxlive::core::nodes::GridDeformer>(project::incActivePuppet()->findNodeById(id));
                auto data=serializedJson(grid);auto xs=ngRigNumbers(indexNative(data,"grid_axis_x")),ys=ngRigNumbers(indexNative(data,"grid_axis_y"));
                compat::Slice<Point2> local,world;
                const auto sourceVertices=grid->getVertices();
                for(std::size_t i=0;i<sourceVertices.size();++i){auto p=sourceVertices.at(i);local.append(Point2(p.x,p.y));world.append(toRoot(grid,p.x,p.y));}
                auto values=[&] {
                    auto sampled=sampledSurface(target,world,1.);
                    if (!sampled.empty()) return sampled;
                    const auto sampleXs=ngRigNumbers(indexNative(target,"xs"));
                    const auto sampleYs=ngRigNumbers(indexNative(target,"ys"));
                    const auto sampleDepths=ngRigNumbers(indexNative(target,"depth_model_units"));
                    return registered::ngRigSampleRegisteredDepth(sampleXs,sampleYs,sampleDepths,local);
                }();
                for(auto& value:values)value=std::rint(value/ngRigNumber(indexNative(program,"native_depth_scale"))*1e6)/1e6;
                auto depth=createNativeObject<SetDepthsCommand>();depth->target=grid;
                for(auto v:values)depth->depths.append(static_cast<float>(v));commandSource(
                    [&] {
                        return depth;
                    },
                    [&] {
                        return editorContext();
                    });
                generated=objectEvidence({{stringLiteralEvidence("xs"),valuesJson(xs)},{stringLiteralEvidence("ys"),valuesJson(ys)},{stringLiteralEvidence("depth"),valuesJson(values)},
                    {stringLiteralEvidence("points"),ngRigPointsJson(world)},{stringLiteralEvidence("processor"),"grid"},{stringLiteralEvidence("direct_mesh_definition"),false}});
            });
            for(auto& updated:indexNative(result,"targets").sourceArrayValue())if(uuid(indexNative(updated,"grid"))==id)
                for(auto key:{"xs","ys","depth","points"})assignNative(updated,key,indexNative(generated,key));
            task->previewJson(nativeText({"grid-automesh-",ngRigDigest(indexNative(target,"domain_id")).view().substr(0,16)}),generated);
        }
        task->runOnMainThread([&] {
            auto puppet=project::incActivePuppet();auto root=puppet->findNodeById(uuid(indexNative(result,"rigRoot")));
            for(auto source:get(state,"source_group_grids",JsonArray{}).sourceArrayValue()) {
                auto node=std::dynamic_pointer_cast<nicxlive::core::nodes::Deformable>(puppet->findNodeById(uuid(indexNative(source,"grid"))));
                for(auto target:indexNative(result,"targets").sourceArrayValue())if(uuid(indexNative(target,"grid"))==uuid(indexNative(source,"surface"))) {
                    const auto frame=ngRigNumbers(indexNative(target,"parent_to_root"));
                    compat::Slice<Point2> points;
                    const auto sourceVertices=node->getVertices();
                    for(std::size_t i=0;i<sourceVertices.size();++i){const auto v=sourceVertices.at(i);
                        points.append(toRoot(node,v.x,v.y));}
                    auto values=[&] {
                        auto sampled=sampledSurface(target,points,ngRigNumber(indexNative(program,"native_depth_scale")));
                        if (!sampled.empty()) return sampled;
                        for (auto& p : points) {
                            p[0]-=readNativeArray(frame,2,1187);
                            p[1]-=readNativeArray(frame,5,1187);
                        }
                        const auto sampleXs=ngRigNumbers(indexNative(target,"xs"));
                        const auto sampleYs=ngRigNumbers(indexNative(target,"ys"));
                        const auto sampleDepths=ngRigNumbers(indexNative(target,"depth"));
                        return registered::ngRigSampleRegisteredDepth(sampleXs,sampleYs,sampleDepths,points);
                    }();
                    auto depth=createNativeObject<SetDepthsCommand>();depth->target=node;
                    for(auto value:values)depth->depths.append(static_cast<float>(value));commandSource(
                        [&] {
                            return depth;
                        },
                        [&] {
                            return editorContext();
                        });
                    if(auto rule=target.sourceObjectRef().if_contains("bone_influence_rule")) {
                        auto influence=createNativeObject<SetDepthBoneInfluenceRuleCommand>();influence->root=root;influence->target=node;
                        influence->rule=compat::ngJsonStringify(*rule);commandSource(
                            [&] {
                                return influence;
                            },
                            [&] {
                                return editorContext();
                            });
                    }break;
                }
            }
        });
    }
    return result;
}
}
