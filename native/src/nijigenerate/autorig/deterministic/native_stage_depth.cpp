#include "detail/native_stage.hpp"
#include "native_stage.hpp"
#include "detail/evidence.hpp"
#include "detail/head_draw_order.hpp"
#include "geometry.hpp"
#include "controls_projection.hpp"
#include "detail/face_silhouette.hpp"
#include "detail/head_surface_ridge.hpp"
#include "registered.hpp"
#include <nijigenerate/project.hpp>
#include <nijigenerate/ext/nodes/exdepthbone_node.hpp>
#include <nijigenerate/ext/nodes/exdepthmapped.hpp>
#include <nijigenerate/core/math/homogeneous.hpp>
#include <nijigenerate/commands/binding/binding_commands.hpp>
#include <nijigenerate/commands/depth/bone_commands.hpp>
#include <nijigenerate/commands/depth/bone_key_projection.hpp>
#include <nijigenerate/commands/model/set_deform_binding_commands.hpp>
#include <param/binding_impl.hpp>
#include <nodes/deformable.hpp>
#include <nijigenerate/core/math/source_matrix_inverse.hpp>

namespace nijigenerate::autorig::deterministic::native_detail {
using namespace evidence::detail;
namespace {
template<class T> Json numericArray(const compat::Slice<T>& values) {
    core::settings::SettingsJsonArray result;
    for (auto value : values) result.append(value);
    return result;
}

// Head::Root and the neck skin follow the same torso grid. Restore the
// projected neck span lost to forward pitch using that shared deformation.
bool compensateNeckPitch(const compat::Slice<Point2>& rest,
    const compat::Slice<double>& xs, const compat::Slice<double>& ys,
    compat::Slice<compat::Slice<Point2>>& keys, const nicxlive::core::param::Parameter& parameter,
    Point2 top, Point2 base, double radius) {
    const auto length = std::hypot(base[0]-top[0], base[1]-top[1]);
    if (length <= .1*radius || radius <= 0.) return false;
    const Point2 axis{(base[0]-top[0])/length, (base[1]-top[1])/length};
    compat::Slice<double> weights;
    for (const auto point : rest) {
        const Point2 delta{point[0]-top[0],point[1]-top[1]};
        const auto along = delta[0]*axis[0]+delta[1]*axis[1];
        const auto across = std::abs(delta[0]*axis[1]-delta[1]*axis[0]);
        const auto t = std::clamp(along/length,0.,1.);
        const auto u = std::clamp((across-radius)/radius,0.,1.);
        weights.append((1.-t*t*(3.-2.*t))*(1.-u*u*(3.-2.*u)));
    }
    const compat::Slice<Point2> anchors{top,base};
    const auto falloff = registered::ngRigSampleRegisteredDepth(xs,ys,weights,anchors);
    const auto spanWeight = falloff[0]-falloff[1];
    if (spanWeight < .5) return false;
    const auto ny = parameter.axisPoints[1].size();
    const auto neutralPitch = parameter.findClosestKeypoint(parameter.defaults).y;
    const auto axialSpan = [&](const compat::Slice<Point2>& key) {
        compat::Slice<double> axial;
        for (const auto point : key) axial.append(point[0]*axis[0]+point[1]*axis[1]);
        const auto samples = registered::ngRigSampleRegisteredDepth(xs,ys,axial,anchors);
        return samples[1]-samples[0];
    };
    bool changed = false;
    for (std::size_t x=0; x<parameter.axisPoints[0].size(); ++x) {
        const auto neutralSpan = axialSpan(keys[x*ny+neutralPitch]);
        for (std::size_t y=neutralPitch+1; y<ny; ++y) {
            auto& key = keys[x*ny+y];
            const auto compression = neutralSpan-axialSpan(key);
            if (compression <= 0.) continue;
            for (std::size_t i=0; i<key.size(); ++i) {
                const auto correction = compression*weights[i]/spanWeight;
                key[i][0] -= axis[0]*correction;
                key[i][1] -= axis[1]*correction;
            }
            changed = true;
        }
    }
    return changed;
}

void bakeSharedNeckRoll(const Json& state, const std::shared_ptr<nicxlive::core::Puppet>& puppet,
    const std::shared_ptr<nicxlive::core::param::Parameter>& parameter) {
    const auto root=std::dynamic_pointer_cast<ext::nodes::ExDepthRigRoot>(
        puppet->findNodeById(uuid(state.sourceIndexValue("rigRoot"))));
    std::shared_ptr<ext::nodes::ExDepthBone> head, neck;
    for (auto bone : root->depthBones()) {
        if (bone->boneId.view()=="Head") head=bone;
        if (bone->boneId.view()=="Neck") neck=bone;
    }
    enforceNative(head && neck,"Face roll needs head and neck bones",1575);

    // The head has its own pivot at the upper attachment. Follow that same
    // rotation across the upper neck, fading to the stationary shoulder end.
    const Point2 top{head->restHead.x,head->restHead.y};
    const Point2 base{neck->restHead.x,neck->restHead.y};
    const auto span=std::hypot(base[0]-top[0],base[1]-top[1]);
    if (span<=1e-6) return;
    const Point2 down{(base[0]-top[0])/span,(base[1]-top[1])/span};
    const auto headLength=std::hypot(head->restTail.x-top[0],head->restTail.y-top[1]);
    const auto neckProfile=get(state,"neck_pitch_attachment",Json{});
    const double radius=neckProfile.is_null() ? .24*headLength : ngRigNumbers(neckProfile)[2];
    if (radius<=1e-6) return;
    const auto smooth=[](double t) {
        t=std::clamp(t,0.,1.);
        return t*t*(3.-2.*t);
    };
    const auto neutral=parameter->findClosestKeypoint(parameter->defaults).x;
    NativeIntegerMap<std::uint32_t,bool> seen;
    for (auto target : state.sourceIndexValue("targets").sourceArrayValue()) {
        const auto chart=stringGet(target,"chart","");
        if (stringGet(target,"owner","")!="torso" || (chart!="body" && chart!="neck")) continue;
        const auto id=uuid(target.sourceIndexValue("grid"));
        if (seen.contains(id)) continue;
        seen[id]=true;
        const auto grid=puppet->findNodeById(id);
        const auto binding=std::dynamic_pointer_cast<nicxlive::core::param::DeformationParameterBinding>(
            parameter->getBinding(grid,"deform"));
        enforceNative(bool(binding),"Missing torso roll bake",1575);
        const auto xs=ngRigNumbers(target.sourceIndexValue("xs")), ys=ngRigNumbers(target.sourceIndexValue("ys"));
        const auto frame=ngRigNumbers(target.sourceIndexValue("parent_to_root"));
        compat::Slice<Point2> points;
        compat::Slice<double> weights;
        for (auto y : ys) for (auto x : xs) {
            const Point2 p{x+frame[2]-top[0],y+frame[5]-top[1]};
            const double along=p[0]*down[0]+p[1]*down[1];
            const double across=std::abs(p[0]*down[1]-p[1]*down[0]);
            points.append(p);
            weights.append((1.-smooth(along/span))*(1.-smooth((across-radius)/radius)));
        }
        for (std::size_t x=0; x<parameter->axisPoints[0].size(); ++x) {
            if (x==neutral) continue;
            const nicxlive::core::param::Vec2u key{static_cast<unsigned>(x),0};
            const auto original=binding->getValue(key).vertexOffsets;
            enforceNative(original.size()==points.size(),"Neck roll grid size differs from the bake",1575);
            const auto projection=commands::depth::bone::ngDepthBoneKeyProjection(
                root,head->getUUID(),parameter,{key.x,key.y});
            compat::Slice<float> offsets;
            for (std::size_t i=0; i<points.size(); ++i) {
                const auto p=points[i];
                offsets.append(static_cast<float>(original[i].x+
                    weights[i]*((projection[0]-1.)*p[0]+projection[2]*p[1])));
                offsets.append(static_cast<float>(original[i].y+
                    weights[i]*(projection[1]*p[0]+(projection[3]-1.)*p[1])));
            }
            auto context=editorContext({grid});
            context->parameters({parameter});
            context->keyPoint({key.x,key.y});
            context->hasExplicitKeyPoint(true);
            commandSource([&] {return createNativeObject<commands::model::set_deform_binding::SetDeformBindingCommand>(
                compat::RetainedString::fromStaticLiteral("deform"),offsets,true,false);},[&] {return context;});
        }
    }
}
}
Json validateDepthInputs(Json state, Json program, Task task) {
    core::settings::SettingsJsonArray surfaces;
    if (stringGet(state, "kind", "humanoid") != "humanoid") {
        state.sourceIndexAssignSlot(compat::RetainedString::fromStaticLiteral("depth_validation")) = objectEvidence({{stringLiteralEvidence("applicable"), false}, {stringLiteralEvidence("reason"), "Local rig has no depth surfaces"}});
        return state;
    }
    std::array<double, 4> bounds{INFINITY, INFINITY, -INFINITY, -INFINITY};
    task->runOnMainThread([&] {
        auto puppet = project::incActivePuppet();
        auto root = std::dynamic_pointer_cast<ext::nodes::ExDepthRigRoot>(puppet->findNodeById(uuid(state.sourceIndexValue("rigRoot"))));
        enforceNative(bool(root),"Depth input root is missing",1470);
        for (auto target : state.sourceIndexValue("targets").sourceArrayValue()) {
            auto grid = std::dynamic_pointer_cast<nicxlive::core::nodes::Deformable>(puppet->findNodeById(uuid(target.sourceIndexValue("grid"))));
            auto mapped = std::dynamic_pointer_cast<ext::nodes::DepthMappedNode>(grid);
            enforceNative(grid && mapped,"Depth input grid is missing",1474);
            auto raw = mapped->copyDepths(); auto expected = ngRigNumbers(target.sourceIndexValue("depth"));
            enforceNative(raw.size() == expected.size(),"Stored depth length differs from the compiled program",1476);
            for (std::size_t i = 0; i < raw.size(); ++i)
                enforceNative(std::isfinite(raw[i]) && std::abs(raw[i] - expected[i]) <= 1e-7,"Stored grid depth differs from the compiled program",1477);
            const auto rootInverse = core::math::source_matrix::inverse(root->transform().matrix());
            const auto gridMatrix = grid->transform().matrix();
            const auto transform = rootInverse * gridMatrix;
            compat::Slice<double> zs;
            for (auto vertex : grid->getVertices()) {
                auto point = core::math::ngTransformHomogeneousPoint(transform, {vertex.x, vertex.y, 0});
                bounds[0] = dmin(bounds[0], point.x); bounds[1] = dmin(bounds[1], point.y);
                bounds[2] = dmax(bounds[2], point.x); bounds[3] = dmax(bounds[3], point.y);
                zs.append(point.z);
            }
            core::settings::SettingsJsonArray sources;
            bool bound = false;
            const auto bindings = root->bindings;
            for (auto binding : bindings) if (binding.targetUuid == grid->getUUID()) {
                bound = true;
                for (auto bone : binding.sourceBoneUuids) {
                    auto settings = binding.sourceSetting(bone);
                    enforceNative(std::isfinite(settings.depthScale) && std::isfinite(settings.depthOffset) &&
                        std::isfinite(settings.rotation) && std::isfinite(settings.weight),"Nonfinite depth source settings",1493);
                    sources.append(objectEvidence({{stringLiteralEvidence("bone"), bone}, {stringLiteralEvidence("depth_scale"), settings.depthScale},
                        {stringLiteralEvidence("depth_offset"), settings.depthOffset}, {stringLiteralEvidence("rotation"), settings.rotation}, {stringLiteralEvidence("weight"), settings.weight}}));
                }
            }
            enforceNative(bound && !sources.empty(),"Depth grid has no bone sources",1500);
            surfaces.append(objectEvidence({{stringLiteralEvidence("grid"), target.sourceIndexValue("grid")}, {stringLiteralEvidence("raw_depth"), numericArray(raw)},
                {stringLiteralEvidence("vertex_z"), numericArray(zs)}, {stringLiteralEvidence("sources"), sources}}));
        }
    });
    const double observedScale = dmax(1., dmax(bounds[2] - bounds[0], bounds[3] - bounds[1]) * .42 / 2.9);
    const double expectedScale = ngRigNumber(program.sourceIndexValue("native_depth_scale"));
    enforceNative(std::abs(observedScale - expectedScale) <= dmax(.001, observedScale * 1e-5),"Observed native depth unit differs from the compiled scale",1507);
    for (auto& surface : surfaces) {
        auto raw = ngRigNumbers(surface.sourceIndexValue("raw_depth")), zs = ngRigNumbers(surface.sourceIndexValue("vertex_z"));
        for (auto& source : surface.sourceIndexValue("sources").sourceArrayValue()) {
            double low = INFINITY, high = -INFINITY;
            for (std::size_t i = 0; i < raw.size(); ++i) {
                const auto scaled=raw[i]*ngRigNumber(source.sourceIndexValue("depth_scale"));
                const auto shifted=scaled+ngRigNumber(source.sourceIndexValue("depth_offset"));
                const auto modelDepth=shifted*observedScale;
                double effective=modelDepth+readNativeArray(zs,i,1515);
                enforceNative(std::isfinite(effective),"Nonfinite effective depth",1516);
                low = dmin(low, effective); high = dmax(high, effective);
            }
            source.sourceIndexAssignSlot(compat::RetainedString::fromStaticLiteral("effective_z_range_model")) = array({low, high});
            source.sourceIndexAssignSlot(compat::RetainedString::fromStaticLiteral("effective_relief_model")) = high - low;
        }
    }
    state.sourceIndexAssignSlot(compat::RetainedString::fromStaticLiteral("depth_validation")) = objectEvidence({{stringLiteralEvidence("applicable"), true}, {stringLiteralEvidence("depth_units_verified"), true},
        {stringLiteralEvidence("observed_scale"), observedScale}, {stringLiteralEvidence("compiled_scale"), expectedScale}, {stringLiteralEvidence("surfaces"), surfaces},
        {stringLiteralEvidence("visual_volume_accepted"), false}});
    return state;
}

namespace {
// Project one cranial volume for the scalp silhouette. A per-scanline
// warp mistakes the cheek profile for the back of the skull and shears
// locks which pass through several rows of the shared grid.
struct RearHairEnvelope {
    head_surface::Frame axes;
    Point3 center, radii;
    double nape;

    std::vector<head_surface::Row> outline, axialProfile;
    double centerMaterialRelief;
    compat::Slice<double> depthX,depthY,depthFrame;
    compat::Slice<Point2> depthField;
    double depthDet;

    RearHairEnvelope(const Json& data,const Json& carrier) {
        depthX=ngRigNumbers(indexNative(carrier,"xs"));
        depthY=ngRigNumbers(indexNative(carrier,"ys"));
        depthFrame=ngRigNumbers(indexNative(carrier,"parent_to_root"));
        depthDet=depthFrame[0]*depthFrame[4]-depthFrame[1]*depthFrame[3];
        enforceNative(std::abs(depthDet)>1e-8,"Rear hair depth frame is singular",__LINE__);
        for (auto z : ngRigNumbers(indexNative(carrier,"depth_model_units"))) depthField.append(Point2{z,0.});
        if (const auto rows=data.sourceObjectRef().if_contains("outline_rows"))
            for (const auto& row : rows->sourceArrayValue()) {
                const auto values=ngRigNumbers(row);
                outline.push_back({values[0],{values[1],values[2]}});
            }
        axes.tangent=ngRigPoint(indexNative(data,"side"));
        axes.normal={-axes.tangent[1],axes.tangent[0]};
        const auto c=ngRigNumbers(indexNative(data,"center")),r=ngRigNumbers(indexNative(data,"radii"));
        center={c[0],c[1],c[2]};
        radii={r[0],r[1],r[2]};
        nape=ngRigNumber(indexNative(data,"nape_y"));
        if (const auto profile=data.sourceObjectRef().if_contains("axial_profile"))
            for (const auto& row : profile->sourceArrayValue()) {
                const auto v=ngRigNumbers(row);
                axialProfile.push_back({v[0],{v[1],v[2]}});
            }
        const auto pole=axes.model(center);
        const auto local=controls_detail::gridLocal({pole[0],pole[1]},depthFrame,depthDet);
        centerMaterialRelief=std::clamp(controls_detail::gridSample(depthField,depthX,depthY,local)[0]-
            center[2],-radii[2],radii[2]);

    }

    compat::Slice<float> offsets(const Json& target,const compat::Slice<Point2>& baked,
        const compat::Slice<double>& projection) const {
        const auto f=ngRigNumbers(indexNative(target,"parent_to_root"));
        const double det=f[0]*f[4]-f[1]*f[3];
        enforceNative(std::abs(det)>1e-8,"Rear hair grid frame is singular",__LINE__);
        const auto xs=ngRigNumbers(indexNative(target,"xs")),ys=ngRigNumbers(indexNative(target,"ys"));
        const std::span<const double> matrix(projection.data(),projection.size());
        const auto project=[&](Point3 p){ return axes.local(head_surface::project(axes.model(p),matrix)); };
        const auto origin=project(center);
        const auto normal=project({center[0],center[1],center[2]+1.});
        // A projected ellipsoid is an ellipse with shape matrix A*A^T,
        // where the columns of A are the projected 3D semiaxes. Its positive
        // square root transports the painted contour without reflection.
        double xx=0.,xy=0.,yy=0.;
        for (std::size_t i=0;i<3;++i) {
            auto axis=center;
            axis[i]+=radii[i];
            const auto p=project(axis);
            const double dx=p[0]-origin[0],dy=p[1]-origin[1];
            xx+=dx*dx; xy+=dx*dy; yy+=dy*dy;
        }
        const double area=std::sqrt(std::max(0.,xx*yy-xy*xy));
        const double trace=std::sqrt(xx+yy+2.*area);
        compat::Slice<float> values;
        for (auto y : ys) for (auto x : xs) {
            const Point2 world{f[0]*x+f[1]*y+f[2],f[3]*x+f[4]*y+f[5]};
            const auto p=axes.local(world);
            const double u=(p[0]-center[0])/radii[0],v=(std::min(p[1],nape)-center[1])/radii[1];
            const double dx=origin[0]+((xx+area)*u+xy*v)/trace-p[0];
            const double dy=origin[1]+(xy*u+(yy+area)*v)/trace-std::min(p[1],nape);
            // Keep the outline on its projected support. Inside that outline
            // the registered strand depths produce real yaw/pitch parallax:
            // the forward-facing and side portions no longer slide together.
            double lateral=u;
            if (!outline.empty()) {
                const auto edges=head_surface::sample(outline,std::min(p[1],nape));
                if (edges[1]>edges[0]) lateral=(2.*p[0]-edges[0]-edges[1])/(edges[1]-edges[0]);
            }
            const auto meridian=axialProfile.empty() ? Point2{0.,std::max(0.,1.-v*v)} :
                head_surface::sample(axialProfile,std::min(p[1],nape));
            // The sagittal center shifts from crown to ear to nape. Depth
            // within each section goes smoothly to the common temple seam.
            const double relief=meridian[0]+centerMaterialRelief*meridian[1]*
                std::max(0.,1.-lateral*lateral);
            const auto delta=axes.model({dx+(normal[0]-origin[0])*relief,
                dy+(normal[1]-origin[1])*relief,0.});
            const auto original=baked[values.size()/2];
            // Carry the attachment through the nape. Below it, transport
            // free lengths into their own baked motion over one scalp radius.
            const double w=head_surface::ease((p[1]-nape)/radii[1]);
            values.append(static_cast<float>(std::lerp((f[4]*delta[0]-f[1]*delta[1])/det,original[0],w)));
            values.append(static_cast<float>(std::lerp((f[0]*delta[1]-f[3]*delta[0])/det,original[1],w)));
        }
        return values;
    }
};

// Every material on the face, including animated facial features, uses this
// one chart. Visibility of the side of the skull is resolved on the skin.
struct FaceChart {
    std::vector<Point3> shell;
    std::vector<head_surface::EyePatch> eyes;
    std::map<std::uint32_t,std::vector<Point3>> gridSurface;

    explicit FaceChart(const Json& surface) {
        if (const auto patches=surface.sourceObjectRef().if_contains("eye_patches")) {
            for (const auto& item : patches->sourceArrayValue()) {
                const auto v=ngRigNumbers(item);
                enforceNative(v.size()==12,"Invalid fitted eye patch",__LINE__);
                eyes.push_back({{v[0],v[1]},{v[2],v[3]},{v[4],v[5]},
                    {v[6],v[7],v[8],v[9],v[10],v[11]}});
            }
        }
        for (const auto& v : indexNative(surface,"points").sourceArrayValue()) {
            const auto p=ngRigNumbers(v);
            shell.push_back({p[0],p[1],p[2]});
        }
        enforceNative(shell.size()==head_surface::rowCount*head_surface_reference::columns,
            "Fitted facial chart is incomplete",__LINE__);
        if (!eyes.empty()) {
            const auto z=ngRigNumbers(indexNative(surface,"eye_base_depths"));
            enforceNative(z.size()==shell.size(),"Invalid base surface for fitted eyes",__LINE__);
            for (std::size_t i=0;i<z.size();++i) shell[i][2]=z[i];
        }
    }

    compat::Slice<float> offsets(const Json& target,const compat::Slice<double>& projection) {
        const auto f=ngRigNumbers(indexNative(target,"parent_to_root"));
        const double det=f[0]*f[4]-f[1]*f[3];
        enforceNative(std::abs(det)>1e-8,"Face grid frame is singular",__LINE__);
        auto& points=gridSurface[uuid(indexNative(target,"grid"))];
        if (points.empty()) {
            const auto xs=ngRigNumbers(indexNative(target,"xs")),ys=ngRigNumbers(indexNative(target,"ys"));
            points.reserve(xs.size()*ys.size());
            for (auto y : ys) for (auto x : xs) {
                const Point2 rest{f[0]*x+f[1]*y+f[2],f[3]*x+f[4]*y+f[5]};
                points.push_back({rest[0],rest[1],head_surface::frontDepthAt(shell,rest,eyes)});
            }
        }
        compat::Slice<float> result;
        for (const auto p : points) {
            const auto q=head_surface::project(p,{projection.data(),projection.size()});
            const double x=q[0]-p[0],y=q[1]-p[1];
            result.append(static_cast<float>((f[4]*x-f[1]*y)/det));
            result.append(static_cast<float>((f[0]*y-f[3]*x)/det));
        }
        return result;
    }
};

} // namespace

Json bakeAngles(Json state, Json program, Task task) {
    if (stringGet(state, "kind", "humanoid") != "humanoid") return state;
    std::optional<FaceChart> face;
    if (const auto surface=program.sourceObjectRef().if_contains("head_fitted_surface");
        surface && surface->sourceObjectRef().if_contains("painted_rim")) face.emplace(*surface);
    std::optional<RearHairEnvelope> rear;
    std::optional<std::uint32_t> rearGrid;
    if (const auto data=program.sourceObjectRef().if_contains("rear_hair_surface");
        data && data->sourceObjectRef().if_contains("radii")) {
        const auto cap=uuid(indexNative(*data,"part"));
        for (const auto& target : indexNative(state,"targets").sourceArrayValue())
            if (uuid(indexNative(target,"part"))==cap) { rearGrid=uuid(indexNative(target,"grid")); break; }
        if (rearGrid) for (const auto& carrier : indexNative(program,"carriers").sourceArrayValue())
            if (uuid(indexNative(carrier,"part"))==cap) { rear.emplace(*data,carrier); break; }
    }
    bool usedFaceEnvelope=false;
    const std::array<compat::RetainedString, 4> names{
        compat::RetainedString::fromStaticLiteral("Face::Yaw-Pitch"),
        compat::RetainedString::fromStaticLiteral("Face::Roll"),
        compat::RetainedString::fromStaticLiteral("Body::Yaw-Pitch"),
        compat::RetainedString::fromStaticLiteral("Body::Roll")};
    task->runOnMainThread([&] {
        auto puppet = project::incActivePuppet();
        NativeIntegerMap<std::uint32_t, bool> grids;
        for (auto target : state.sourceIndexValue("targets").sourceArrayValue()) grids[uuid(target.sourceIndexValue("grid"))]=true;
        for (auto source : get(state, "source_group_grids", core::settings::SettingsJsonArray{}).sourceArrayValue())
            grids[uuid(source.sourceIndexValue("grid"))]=true;
        for (const auto& name : names) {
            auto parameter = parameterByName(puppet, name);
            enforceNativeLazy(bool(parameter),[&] { return nativeText({"Standard rig parameter missing: ",name.view()}); },1541);
            auto context = editorContext(); context->parameters({parameter});
            const auto bindings = parameter->bindings;
            for (auto binding : bindings)
                if (binding->getNameDescriptor().view() == "deform" &&
                    grids.contains(compat::ngRequireObject(binding->getTarget().getResource())->getUUID())) {
                    auto active = context->activeBindings(); active.append(binding); context->activeBindings(active);
                }
            if (!context->activeBindings().empty())
                commandSource(
                    [&] {
                        return createNativeObject<commands::binding::RemoveBindingCommand>();
                    },
                    [&] {
                        return context;
                    });
        }
        const auto parameters = puppet->parameters;
        for (auto parameter : parameters) parameter->value = parameter->defaults;
        puppet->update();
    });
    core::settings::SettingsJsonArray headKeys, legRollKeys;
    for (const auto& name : names) {
        std::size_t nx = 0, ny = 0;
        task->runOnMainThread([&] {
            auto parameter = parameterByName(project::incActivePuppet(), name);
            enforceNativeLazy(bool(parameter),[&] { return nativeText({"Standard rig parameter missing: ",name.view()}); },1557);
            nx = parameter->axisPoints[0].size(); ny = parameter->axisPoints[1].size();
        });
        for (std::size_t x = 0; x < nx; ++x) for (std::size_t y = 0; y < ny; ++y) {
            ngRigCheckpoint(task);
            std::shared_ptr<commands::CommandResult> result;
            task->runOnMainThread([&] {
                auto puppet = project::incActivePuppet(); auto parameter = parameterByName(puppet, name);
                const auto parameters = puppet->parameters;
                for (auto other : parameters) other->value = other->defaults;
                parameter->value = parameter->unmapValue({readNativeArray(parameter->axisPoints[0],x,1566),
                    readNativeArray(parameter->axisPoints[1],y,1566)});
                puppet->update();
                auto apply = createNativeObject<commands::depth::bone::ApplyDepthBoneDeformCommand>();
                apply->root = puppet->findNodeById(uuid(state.sourceIndexValue("rigRoot")));
                auto context = editorContext(); context->armedParameters({parameter}); result = commandSource(
                    [&] {
                        return apply;
                    },
                    [&] {
                        return context;
                    });
            });
            result = result->waitForCompletion(); enforceNativeLazy(result->succeeded,[&] { return result->message; },1574);
            settleDepthRefresh(task);
            if (name.view() == "Body::Roll") task->runOnMainThread([&] {
                auto puppet=project::incActivePuppet();auto parameter=parameterByName(puppet,name);
                NativeIntegerMap<std::uint32_t,bool> seen;
                for(auto target:state.sourceIndexValue("targets").sourceArrayValue()) {
                    const auto gridId=uuid(target.sourceIndexValue("grid"));
                    if(!nativeString(target.sourceIndexValue("owner")).view().starts_with("leg:")||seen.contains(gridId))continue;
                    seen[gridId]=true;
                    auto binding=std::dynamic_pointer_cast<nicxlive::core::param::DeformationParameterBinding>(
                        parameter->getBinding(puppet->findNodeById(gridId),"deform"));
                    const nicxlive::core::param::Vec2u kp{static_cast<unsigned>(x),static_cast<unsigned>(y)};
                    enforceNative(binding&&binding->isSet(kp),"Missing native leg roll bake",1575);
                    compat::Slice<double> offsets;
                    for(auto offset:binding->getValue(kp).vertexOffsets){offsets.append(offset.x);offsets.append(offset.y);}
                    legRollKeys.append(objectEvidence({{stringLiteralEvidence("grid"),gridId},
                        {stringLiteralEvidence("key"),array({x,y})},{stringLiteralEvidence("offsets"),numericArray(offsets)}}));
                }
            });
            if (name.view() == "Face::Yaw-Pitch") task->runOnMainThread([&] {
                auto puppet = project::incActivePuppet(); auto parameter = parameterByName(puppet, name);
                auto root = std::dynamic_pointer_cast<ext::nodes::ExDepthRigRoot>(puppet->findNodeById(uuid(state.sourceIndexValue("rigRoot"))));
                std::uint64_t head = 0;
                for (auto bone : root->depthBones()) if (bone->boneId.view() == "Head") head = bone->getUUID();
                compat::Vec2u index{static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y)};
                auto projection = commands::depth::bone::ngDepthBoneKeyProjection(root, head, parameter, index);
                const nicxlive::core::param::Vec2u runtimeIndex{index.x, index.y};
                NativeIntegerMap<std::uint32_t, bool> seen;
                for (auto target : state.sourceIndexValue("targets").sourceArrayValue())
                    if (nativeString(target.sourceIndexValue("owner")).view() == "head" && !seen.contains(uuid(target.sourceIndexValue("grid")))) {
                        auto grid = puppet->findNodeById(uuid(target.sourceIndexValue("grid")));
                        auto binding = std::dynamic_pointer_cast<nicxlive::core::param::DeformationParameterBinding>(
                            parameter->getBinding(grid, "deform"));
                        enforceNativeLazy(binding && binding->isSet(runtimeIndex),[&] {
                            return nativeText({"Face bake readback is missing: grid=",nativeNumber(grid->getUUID()).view(),
                                " key=(",nativeNumber(x).view(),",",nativeNumber(y).view(),")"});
                        },1587);
                        const auto component=stringGet(target,"reference_component","");
                        const bool fitFace=bool(face) && component=="face";
                        const bool fitRear=rear && rearGrid==grid->getUUID();
                        if ((fitFace || fitRear) &&
                            (runtimeIndex.x!=parameter->findClosestKeypoint(parameter->defaults).x ||
                             runtimeIndex.y!=parameter->findClosestKeypoint(parameter->defaults).y)) {
                            compat::Slice<Point2> baked;
                            for (auto p : binding->getValue(runtimeIndex).vertexOffsets) baked.append(Point2{p.x,p.y});
                            const auto fitted=fitFace ? face->offsets(target,projection) : rear->offsets(target,baked,projection);
                            auto context=editorContext({grid});context->parameters({parameter});
                            context->keyPoint(index);context->hasExplicitKeyPoint(true);
                            commandSource([&] {return createNativeObject<commands::model::set_deform_binding::SetDeformBindingCommand>(
                                compat::RetainedString::fromStaticLiteral("deform"),fitted,true,false);},[&]{return context;});
                            const auto saved=binding->getValue(runtimeIndex).vertexOffsets;
                            enforceNative(saved.size()*2==fitted.size(),"Head grid vertex count changed",__LINE__);
                            for (std::size_t i=0;i<saved.size();++i)
                                enforceNative(std::abs(saved[i].x-fitted[i*2])<.001 &&
                                    std::abs(saved[i].y-fitted[i*2+1])<.001,"Head grid missed its fitted key",__LINE__);
                            usedFaceEnvelope |= fitFace;
                        }
                        compat::Slice<double> offsets;
                        for (auto offset : binding->getValue(runtimeIndex).vertexOffsets) { offsets.append(offset.x); offsets.append(offset.y); }
                        auto value = parameter->unmapValue({readNativeArray(parameter->axisPoints[0],x,1591),
                            readNativeArray(parameter->axisPoints[1],y,1591)});
                        auto keyEvidence=objectEvidence({{stringLiteralEvidence("grid"), target.sourceIndexValue("grid")}, {stringLiteralEvidence("key"), array({x, y})},
                            {stringLiteralEvidence("value"), array({value.x, value.y})}, {stringLiteralEvidence("offsets"), numericArray(offsets)},
                            {stringLiteralEvidence("projection"), numericArray(projection)}});
                        headKeys.append(keyEvidence);
                        seen[uuid(target.sourceIndexValue("grid"))]=true;
                    }
            });
        }
        task->runOnMainThread([&] {
            auto puppet = project::incActivePuppet();
            auto parameter = parameterByName(puppet, name);
            if (name.view()=="Face::Yaw-Pitch") {
                assignNative(state,"head_draw_order",head_draw_order::apply(state,program,headKeys,puppet,parameter));
            }
            if (name.view()=="Face::Roll") {
                parameter->value=parameter->defaults;
                puppet->update();
                bakeSharedNeckRoll(state,puppet,parameter);
            }
            if (name.view()=="Body::Yaw-Pitch") {
                const auto neck = get(state,"neck_pitch_attachment",Json{});
                NodeRef head;
                NativeIntegerMap<std::uint32_t,bool> neckGrids;
                if (!neck.is_null()) {
                    const auto origins = get(state,"material_origins",Json{});
                    const auto id = get(origins,"Head::Root",Json{});
                    if (!id.is_null()) head=puppet->findNodeById(uuid(id));
                    for (auto target : state.sourceIndexValue("targets").sourceArrayValue())
                        if (nativeString(target.sourceIndexValue("role")).view()=="neck")
                            neckGrids[uuid(target.sourceIndexValue("grid"))]=true;
                    parameter->value=parameter->defaults;
                    puppet->update();
                }
                NativeIntegerMap<std::uint32_t,bool> seen;
                for(auto target:state.sourceIndexValue("targets").sourceArrayValue()) {
                    const auto gridId=uuid(target.sourceIndexValue("grid"));
                    const auto owner=nativeString(target.sourceIndexValue("owner")).view();
                    if(!head || owner!="torso" || !neckGrids.contains(gridId) || seen.contains(gridId))continue;
                    seen[gridId]=true;
                    auto node=puppet->findNodeById(gridId);
                    auto binding=std::dynamic_pointer_cast<nicxlive::core::param::DeformationParameterBinding>(
                        parameter->getBinding(node,"deform"));
                    const auto xs=ngRigNumbers(target.sourceIndexValue("xs"));
                    const auto ys=ngRigNumbers(target.sourceIndexValue("ys"));
                    compat::Slice<Point2> rest;
                    for(auto gy:ys)for(auto gx:xs)rest.append(Point2{gx,gy});
                    compat::Slice<compat::Slice<Point2>> keys;
                    for(std::size_t x=0;x<nx;++x)for(std::size_t y=0;y<ny;++y) {
                        auto offsets=binding->getValue({static_cast<unsigned>(x),static_cast<unsigned>(y)}).vertexOffsets;
                        compat::Slice<Point2> posed;
                        for(std::size_t i=0;i<rest.size();++i)posed.append(Point2{rest[i][0]+offsets[i].x,rest[i][1]+offsets[i].y});
                        keys.append(posed);
                    }
                    bool neckCorrected = false;
                    if (head && neckGrids.contains(gridId)) {
                        bool carriesHead = false;
                        for (auto parent=head->parent.lock();parent;parent=parent->parent.lock())
                            if (parent==node) { carriesHead=true; break; }
                        if (carriesHead) {
                            const auto rootToGrid = core::math::source_matrix::inverse(node->transform().matrix())*
                                puppet->root->transform().matrix();
                            const auto worldToGrid = core::math::source_matrix::inverse(node->transform().matrix());
                            const auto dimensions = ngRigNumbers(neck);
                            const auto top = core::math::ngTransformHomogeneousPoint(
                                worldToGrid*head->transform().matrix(),{0,0,0});
                            const auto base = core::math::ngTransformHomogeneousPoint(rootToGrid,
                                {static_cast<float>(dimensions[0]),static_cast<float>(dimensions[1]),0});
                            const auto edge = core::math::ngTransformHomogeneousPoint(rootToGrid,
                                {static_cast<float>(dimensions[0]+dimensions[2]),static_cast<float>(dimensions[1]),0});
                            neckCorrected=compensateNeckPitch(rest,xs,ys,keys,*parameter,
                                {top.x,top.y},{base.x,base.y},std::hypot(edge.x-base.x,edge.y-base.y));
                        }
                    }
                    if(!neckCorrected)continue;
                    for(std::size_t x=0;x<nx;++x)for(std::size_t y=0;y<ny;++y) {
                        if(y<=parameter->findClosestKeypoint(parameter->defaults).y)continue;
                        compat::Slice<float> offsets;
                        for(std::size_t i=0;i<rest.size();++i) {
                            offsets.append(static_cast<float>(keys[x*ny+y][i][0]-rest[i][0]));
                            offsets.append(static_cast<float>(keys[x*ny+y][i][1]-rest[i][1]));
                        }
                        auto context=editorContext({node});context->parameters({parameter});
                        context->keyPoint({static_cast<unsigned>(x),static_cast<unsigned>(y)});context->hasExplicitKeyPoint(true);
                        commandSource([&] {return createNativeObject<commands::model::set_deform_binding::SetDeformBindingCommand>(
                            compat::RetainedString::fromStaticLiteral("deform"),offsets,true,false);},[&] {return context;});
                        // The editor normalizes float offsets through its mesh. Record the
                        // actual binding, as the ordinary bake does, for exact later checks.
                        const auto actual=binding->getValue({static_cast<unsigned>(x),static_cast<unsigned>(y)}).vertexOffsets;
                        for(std::size_t i=0;i<actual.size();++i) {
                            enforceNative(std::abs(actual[i].x-offsets[i*2])<.0003&&
                                std::abs(actual[i].y-offsets[i*2+1])<.0003,"Neck pitch correction readback differs",1575);
                        }
                    }
                }
            }
            parameter->value = {0, 0}; puppet->update();
        });
    }
    assignNative(state,"fitted_face_grid",usedFaceEnvelope);
    state.sourceIndexAssignSlot(compat::RetainedString::fromStaticLiteral("native_leg_roll_keys")) = legRollKeys;
    state.sourceIndexAssignSlot(compat::RetainedString::fromStaticLiteral("native_head_keys")) = headKeys;
    state.sourceIndexAssignSlot(compat::RetainedString::fromStaticLiteral("depth_angle_program_sha256")) = core::settings::SettingsString(ngRigDigest(Json(headKeys)));
    return state;
}
}
