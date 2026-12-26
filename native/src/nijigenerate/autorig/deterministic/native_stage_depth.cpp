#include "detail/native_stage.hpp"
#include "detail/rig_bones.hpp"
#include "native_stage.hpp"
#include "detail/evidence.hpp"
#include "detail/head_draw_order.hpp"
#include "geometry.hpp"
#include "controls_projection.hpp"
#include "detail/face_silhouette.hpp"
#include "detail/head_surface_ridge.hpp"
#include "detail/hair_surface.hpp"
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
#include <nodes/grid_deformer.hpp>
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
        NativeIntegerMap<std::uint32_t,bool> inspected;
        for (auto target : state.sourceIndexValue("targets").sourceArrayValue()) {
            const auto id = uuid(target.sourceIndexValue("grid"));
            if (inspected.contains(id)) continue;
            inspected[id] = true;
            auto grid = std::dynamic_pointer_cast<nicxlive::core::nodes::Deformable>(puppet->findNodeById(id));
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

// At the temple, a different point on the same cranial section becomes the
// outline as the head turns. Preserve the painted overlap there while the
// interior of the fringe rotates on its fitted depth surface.
struct FringeEnvelope {
    hair_surface::Shell shell;
    std::vector<Point3> localMesh;
    std::map<double,hair_surface::Section> sections;

    std::vector<head_surface::Row> templeCoverage;

    FringeEnvelope(const Json& field,const Json& surface,const Json& program) : shell(hair_surface::decode(field)) {
        if (const auto rows=program.sourceObjectRef().if_contains("fringe_temple_coverage")) {
            for (const auto& value : rows->sourceArrayValue()) {
                const auto row=ngRigNumbers(value);
                templeCoverage.push_back({row[0],{row[1],row[2]}});
            }
        }
        for (const auto& item : indexNative(surface,"points").sourceArrayValue()) {
            const auto p=ngRigNumbers(item);
            const auto q=shell.frame.local({p[0],p[1]});
            localMesh.push_back({q[0],q[1],p[2]});
        }
    }

    compat::Slice<float> offsets(const Json& target,const compat::Slice<double>& projection) {
        const auto f=ngRigNumbers(indexNative(target,"parent_to_root"));
        const double det=f[0]*f[4]-f[1]*f[3];
        enforceNative(std::abs(det)>1e-8,"Fringe grid frame is singular",__LINE__);
        const auto xs=ngRigNumbers(indexNative(target,"xs")),ys=ngRigNumbers(indexNative(target,"ys"));
        const double gap=ngRigNumber(indexNative(target,"hair_shell_offset"));
        const std::span<const double> matrix(projection.data(),projection.size());
        const auto lateral=[&](Point3 p) {
            return shell.frame.local(head_surface::project(shell.frame.model(p),matrix))[0];
        };
        compat::Slice<float> result;
        for (auto y : ys) for (auto x : xs) {
            const Point2 rest{f[0]*x+f[1]*y+f[2],f[3]*x+f[4]*y+f[5]};
            const auto p=shell.frame.local(rest);
            auto [it,added]=sections.try_emplace(p[1]);
            if (added) it->second=hair_surface::sectionAt(p[1],localMesh);
            const auto& row=it->second;
            const auto z=shell.depth(rest,true)+gap;
            auto q=head_surface::project({rest[0],rest[1],z},matrix);
            if (!row.front.empty() && row.right-row.left>gap) {
                const double mid=std::midpoint(row.left,row.right);
                const int side=p[0]<mid ? -1 : 1;
                const double edge=side<0 ? row.left : row.right;
                const auto rim=shell.frame.model({edge,p[1],0.});
                const double rigid=lateral({edge,p[1],shell.depth({rim[0],rim[1]},true)+gap});
                double extra=0.;
                // A bang can reveal the curved front of the fringe as it turns.
                // The posterior half of the skull is not part of that painted strip.
                for (const auto& vertex : row.front) {
                    if (side*(vertex[0]-mid)<0.) continue;
                    const auto sample=shell.frame.model({vertex[0],p[1],0.});
                    const auto depth=shell.depth({sample[0],sample[1]},true)+gap;
                    extra=std::max(extra,side*(lateral({vertex[0],p[1],depth})-rigid));
                }
                // A continuous painted hairline also covers the skin which
                // rotates into view. Preserve this overlap only where the
                // neutral artwork assigns the temple to the bangs.
                if (!templeCoverage.empty()) {
                    const double coverage=head_surface::sample(templeCoverage,p[1])[side>0];
                    double scalp=extra;
                    if (coverage>0.) for (const auto& vertex : row.front)
                        scalp=std::max(scalp,side*(lateral({vertex[0],p[1],vertex[1]+gap})-rigid));
                    extra=std::lerp(extra,scalp,coverage);
                }
                // Only bridge a gap the painted fringe's own clearance can cover.
                // A silhouette point from across the row is not extra hair geometry.
                const double clearance=std::abs(gap)*std::hypot(matrix[4],matrix[5]);
                if (extra>0.) extra=clearance*extra/(clearance+extra);
                const double u=std::clamp((p[0]-mid)/(edge-mid),0.,1.);
                const double widthFade=head_surface::ease((row.right-row.left)/(12.*gap));
                const double shift=side*extra*u*u*u*widthFade;
                q[0]+=shift*shell.frame.tangent[0];
                q[1]+=shift*shell.frame.tangent[1];
            }
            const double dx=q[0]-rest[0],dy=q[1]-rest[1];
            result.append(static_cast<float>((f[4]*dx-f[1]*dy)/det));
            result.append(static_cast<float>((f[0]*dy-f[3]*dx)/det));
        }
        return result;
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

// Translation comes from sampling the parent grid at the neck tip. Only
// the independent angular component belongs on the editable head origin.
void fitNeckRoll(const Json& state, const RigTargets& boneTargets, PuppetRef puppet, const NodeRef& origin,
                 const std::shared_ptr<ext::nodes::ExDepthRigRoot>& rig,
                 contracts::Point2 skinTop) {
    namespace rt = nicxlive::core;
    using Grid = rt::nodes::GridDeformer;
    using Scalar = rt::param::ValueParameterBinding;
    using Field = rt::param::DeformationParameterBinding;
    using Key = rt::param::Vec2u;
    using core::math::ngTransformHomogeneousPoint;
    using core::math::source_matrix::inverse;
    auto carrier=std::dynamic_pointer_cast<Grid>(origin->parentPtr());
    enforceNative(carrier && carrier->translateChildren,"Head root must follow its parent grid",__LINE__);
    const auto head = rigBone(rig,boneTargets,"rig/bone/head_top");
    const auto neck = rigBone(rig,boneTargets,"rig/bone/head_root");
    const auto roll = rigParameter(state,puppet,"Face::Roll");
    auto rotation = std::dynamic_pointer_cast<Scalar>(roll->getBinding(neck,"transform.r.z"));
    enforceNative(rotation && head->parentPtr() == neck,"Missing head and neck roll sources",__LINE__);
    for (auto p : puppet->parameters) p->value = p->defaults;
    puppet->update();

    // Grids with these semantic roles carry the actual painted neck, either
    // as a separate layer or integrated in the torso. Clothing has zero weight.
    NativeIntegerMap<std::uint32_t,bool> skinGrids;
    for (const auto& target : indexNative(state,"targets").sourceArrayValue()) {
        const auto chart = stringGet(target,"chart","");
        const auto id = uuid(indexNative(target,"grid"));
        const bool skin = stringGet(target,"owner","") == "torso" && (chart == "body" || chart == "neck");
        if (skin || !skinGrids.contains(id)) skinGrids[id] = skin;
    }
    skinGrids[carrier->getUUID()] = true;
    const auto targets = roll->bindings;
    auto angle=std::dynamic_pointer_cast<Scalar>(roll->getOrAddBinding(origin,"transform.r.z"));
    for (unsigned x=0;x<roll->axisPoints[0].size();++x)
        angle->setValue(Key{x,0},rotation->getValue(Key{x,0}));
    angle->setInterpolateMode(rotation->interpolateMode());
    angle->reInterpolate();
    const auto base=neck->restHead;
    const double dx=base.x-skinTop[0], dy=base.y-skinTop[1], span=std::hypot(dx,dy);
    const double radius=.24*std::hypot(head->restTail.x-head->restHead.x,head->restTail.y-head->restHead.y);
    if (span<1e-4 || radius<1e-4) return;
    const auto rootMatrix = puppet->root->transform().matrix();
    const auto toRoot = inverse(rootMatrix);
    const auto hold=[](double t){t=std::clamp(t,0.,1.);return 1.-t*t*(3.-2.*t);};
    for (auto b : targets) {
        auto binding=std::dynamic_pointer_cast<Field>(b);
        auto grid=std::dynamic_pointer_cast<Grid>(b->getTarget().getResource());
        if (!binding || !grid) continue;
        const auto found = skinGrids.find(grid->getUUID());
        if (found == skinGrids.end()) continue;
        const bool skin = found->second;
        const auto matrix=toRoot * grid->transform().matrix();
        const auto back=inverse(matrix);
        const auto vertices=grid->getVertices();
        for (unsigned x=0;x<roll->axisPoints[0].size();++x) {
            const Key key{x,0};
            auto slot=rt::param::cloneBindingValue(binding->getValue(key));
            if (slot.vertexOffsets.size()!=vertices.size()) throw std::runtime_error("Invalid neck skin grid");
            const auto angle=rotation->getValue(key);
            const double cs=std::cos(angle),sn=std::sin(angle);
            for (std::size_t i=0;i<vertices.size();++i) {
                const auto v=vertices[i];
                if (!skin) {slot.vertexOffsets[i]={0,0}; continue;}
                const auto q=ngTransformHomogeneousPoint(matrix,{v.x,v.y,0});
                const double ax=q.x-skinTop[0], ay=q.y-skinTop[1];
                const double weight=hold((ax*dx+ay*dy)/(span*span))*
                    hold((std::abs(ax*dy-ay*dx)/span-radius)/radius);
                const double u=q.x-base.x, w=q.y-base.y;
                const auto local=ngTransformHomogeneousPoint(back,{
                    static_cast<float>(q.x+weight*((cs-1.)*u-sn*w)),
                    static_cast<float>(q.y+weight*(sn*u+(cs-1.)*w)),q.z});
                slot.vertexOffsets[i]={local.x-v.x,local.y-v.y};
            }
            binding->setValue(key,slot);
        }
        binding->reInterpolate();
    }
    puppet->update();
}

Json bakeAngles(Json state, Json program, Task task) {
    if (stringGet(state, "kind", "humanoid") != "humanoid") return state;
    const auto boneTargets = rigTargets(task,state);
    std::optional<FaceChart> face;
    if (const auto surface=program.sourceObjectRef().if_contains("head_fitted_surface");
        surface && surface->sourceObjectRef().if_contains("painted_rim")) face.emplace(*surface);
    std::optional<FringeEnvelope> fringe;
    if (const auto field=program.sourceObjectRef().if_contains("front_hair_shell");
        face && field && field->sourceObjectRef().if_contains("fringe_depth"))
        fringe.emplace(*field,indexNative(program,"head_fitted_surface"),program);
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
            auto parameter = rigParameter(state,puppet, name);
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
            auto parameter = rigParameter(state,project::incActivePuppet(), name);
            enforceNativeLazy(bool(parameter),[&] { return nativeText({"Standard rig parameter missing: ",name.view()}); },1557);
            nx = parameter->axisPoints[0].size(); ny = parameter->axisPoints[1].size();
        });
        for (std::size_t x = 0; x < nx; ++x) for (std::size_t y = 0; y < ny; ++y) {
            ngRigCheckpoint(task);
            std::shared_ptr<commands::CommandResult> result;
            task->runOnMainThread([&] {
                auto puppet = project::incActivePuppet(); auto parameter = rigParameter(state,puppet, name);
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
                auto puppet=project::incActivePuppet();auto parameter=rigParameter(state,puppet,name);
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
                auto puppet = project::incActivePuppet(); auto parameter = rigParameter(state,puppet, name);
                auto root = std::dynamic_pointer_cast<ext::nodes::ExDepthRigRoot>(puppet->findNodeById(uuid(state.sourceIndexValue("rigRoot"))));
                const auto head = rigBone(root,*boneTargets,"rig/bone/head_top")->getUUID();
                compat::Vec2u index{static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y)};
                auto projection = commands::depth::bone::ngDepthBoneKeyProjection(root, head, parameter, index);
                // Registered facial surfaces and their direct Part keys use
                // the same chart before the head is seated on the fitted neck.
                auto headProjection=projection.duplicate();
                const auto headOffset=ngRigNumber(get(state,"head_fitted_depth_offset",0.));
                headProjection[6]+=headProjection[4]*headOffset;
                headProjection[7]+=headProjection[5]*headOffset;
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
                        // Adjacent yaw/pitch cells must share a tangent as a lock of
                        // hair crosses eye level. Preserve the projected key shapes.
                        if (component=="hair_front" || component.starts_with("hair_side/") ||
                            target.sourceObjectRef().if_contains("hair_side_shell"))
                            binding->setInterpolateMode(nicxlive::core::param::InterpolateMode::Cubic);
                        const bool fitFace=bool(face) && component=="face";
                        const bool fitFringe=fringe && component=="hair_front" &&
                            target.sourceObjectRef().if_contains("hair_shell_offset");
                        const bool fitRear=rear && rearGrid==grid->getUUID();
                        if ((fitFace || fitRear || fitFringe) &&
                            (runtimeIndex.x!=parameter->findClosestKeypoint(parameter->defaults).x ||
                             runtimeIndex.y!=parameter->findClosestKeypoint(parameter->defaults).y)) {
                            compat::Slice<Point2> baked;
                            for (auto p : binding->getValue(runtimeIndex).vertexOffsets) baked.append(Point2{p.x,p.y});
                            const auto fitted=fitFace ? face->offsets(target,headProjection) :
                                fitFringe ? fringe->offsets(target,headProjection) : rear->offsets(target,baked,headProjection);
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
                            {stringLiteralEvidence("projection"), numericArray(headProjection)},
                            {stringLiteralEvidence("physical_projection"), numericArray(projection)}});
                        headKeys.append(keyEvidence);
                        seen[uuid(target.sourceIndexValue("grid"))]=true;
                    }
            });
        }
        task->runOnMainThread([&] {
            auto puppet = project::incActivePuppet();
            auto parameter = rigParameter(state,puppet, name);
            if (name.view()=="Face::Yaw-Pitch") {
                assignNative(state,"head_draw_order",head_draw_order::apply(state,program,headKeys,puppet,parameter));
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
    if (const auto top=program.sourceObjectRef().if_contains("neck_roll_top")) {
        task->runOnMainThread([&] {
            auto puppet=project::incActivePuppet();
            auto origin=puppet->findNodeById(uuid(indexNative(indexNative(state,"material_origins"),"Head::Root")));
            auto rig=std::dynamic_pointer_cast<ext::nodes::ExDepthRigRoot>(puppet->findNodeById(uuid(indexNative(state,"rigRoot"))));
            fitNeckRoll(state,*boneTargets,puppet,origin,rig,ngRigPoint(*top));
        });
    }
    assignNative(state,"fitted_face_grid",usedFaceEnvelope);
    state.sourceIndexAssignSlot(compat::RetainedString::fromStaticLiteral("native_leg_roll_keys")) = legRollKeys;
    state.sourceIndexAssignSlot(compat::RetainedString::fromStaticLiteral("native_head_keys")) = headKeys;
    state.sourceIndexAssignSlot(compat::RetainedString::fromStaticLiteral("depth_angle_program_sha256")) = core::settings::SettingsString(ngRigDigest(Json(headKeys)));
    return applyFittedBodyContours(stabilizeFittedBodyGrids(std::move(state),task),task);
}
}
