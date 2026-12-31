#include "detail/worker_snapshot.hpp"
#include "detail/outline_curves.hpp"
#include "fitted_shell.hpp"
#include "fitted_shell_columns.hpp"
#include <chrono>
#include "detail/native_stage.hpp"
#include "detail/rig_bones.hpp"
#include "detail/head_attachment.hpp"
#include "detail/head_surface_ridge.hpp"
#include "detail/head_template_data.hpp"
#include "controls_skin.hpp"
#include "geometry.hpp"
#include "observation.hpp"
#include "../fit3d/artwork.hpp"
#include "../fit3d/neutral.hpp"
#include <nijigenerate/commands/depth/bone_commands.hpp>
#include <nijigenerate/commands/depth/bone_gpu_async.hpp>
#include <nijigenerate/commands/depth/bone_packet_build.hpp>
#include <nijigenerate/commands/depth/detail/bone_fit.hpp>
#include <nijigenerate/commands/depth/detail/bone_runtime.hpp>
#include <nijigenerate/commands/depth/map_commands.hpp>
#include <nijigenerate/commands/model/set_deform_binding_commands.hpp>
#include <nijigenerate/commands/node/node_commands.hpp>
#include <nijigenerate/core/math/homogeneous.hpp>
#include <nijigenerate/core/math/source_matrix_inverse.hpp>
#include <nijigenerate/ext/nodes/exdepthbone_node.hpp>
#include <nijigenerate/ext/nodes/exdepthmapped.hpp>
#include <nijigenerate/ext/joint_attachment.hpp>
#include <nijigenerate/io/project_writer.hpp>
#include <nijigenerate/compat/scope_exit.hpp>
#include <nijigenerate/project.hpp>
#include <nijigenerate/viewport/vertex/automesh/common.hpp>
#include <nodes/deformable.hpp>
#include <nodes/composite.hpp>
#include <nodes/drawable.hpp>
#include <nodes/grid_deformer.hpp>
#include <nodes/part.hpp>
#include <param/binding_impl.hpp>
#include <algorithm>
#include <cctype>
#include <limits>
#include <numeric>
#include <optional>
#include <set>
#include <thread>

namespace nijigenerate::autorig::deterministic::native_detail {
using namespace evidence::detail;
namespace {
using fit3d::XY;
using fit3d::XYZ;
using DrawNode = nicxlive::core::nodes::Deformable;
using Grid = nicxlive::core::nodes::GridDeformer;
using RigRoot = ext::nodes::ExDepthRigRoot;
using Matrix = nicxlive::core::math::Mat4;
using Array = core::settings::SettingsJsonArray;
using Object = core::settings::SettingsJsonObject;
using core::math::ngTransformHomogeneousPoint;
using core::math::source_matrix::inverse;
constexpr auto missing = std::numeric_limits<double>::quiet_NaN();

XY xy(XYZ p) { return {p[0], p[1]}; }
XY add(XY a, XY b, double gain = 1.) { return {a[0]+b[0]*gain, a[1]+b[1]*gain}; }
double dot(XY a, XY b) { return a[0]*b[0]+a[1]*b[1]; }
double distance(XY a, XY b) { return std::hypot(a[0]-b[0], a[1]-b[1]); }

XY toPlane(Matrix transform, XY p) {
    const auto q = ngTransformHomogeneousPoint(transform,{float(p[0]),float(p[1]),0.f});
    return {q.x,q.y};
}

class FittedDepthChart {
public:
    FittedDepthChart(const std::vector<XYZ>& points,std::span<const fit3d::Triangle> faces)
        : bins_(side*side) {
        low_=xy(points.front());
        high_=low_;
        for (const auto& p : points) for (std::size_t axis=0;axis<2;++axis) {
            low_[axis]=std::min(low_[axis],p[axis]);
            high_[axis]=std::max(high_[axis],p[axis]);
        }
        for (const auto& face : faces) {
            const auto& a=points[face[0]];
            const auto& b=points[face[1]];
            const auto& c=points[face[2]];
            const auto u=add(xy(b),xy(a),-1.),v=add(xy(c),xy(a),-1.);
            const auto det=u[0]*v[1]-u[1]*v[0];
            if (std::abs(det)<1.e-9) continue;
            const auto index=triangles_.size();
            triangles_.push_back({a,{v[1]/det,-v[0]/det},{-u[1]/det,u[0]/det},b[2]-a[2],c[2]-a[2]});
            for (auto y=bin(std::min({a[1],b[1],c[1]}),1);y<=bin(std::max({a[1],b[1],c[1]}),1);++y)
                for (auto x=bin(std::min({a[0],b[0],c[0]}),0);x<=bin(std::max({a[0],b[0],c[0]}),0);++x)
                    bins_[y*side+x].push_back(index);
        }
    }

    double area() const { return (high_[0]-low_[0])*(high_[1]-low_[1]); }

    double depth(XY p,bool rear) const {
        if (p[0]<low_[0] || p[0]>high_[0] || p[1]<low_[1] || p[1]>high_[1]) return missing;
        auto depth=rear ? std::numeric_limits<double>::infinity() : -std::numeric_limits<double>::infinity();
        for (const auto index : bins_[bin(p[1],1)*side+bin(p[0],0)]) {
            const auto& t=triangles_[index];
            const auto d=add(p,xy(t.point),-1.);
            const auto u=dot(t.u,d),v=dot(t.v,d);
            if (u< -1.e-7 || v< -1.e-7 || u+v>1.+1.e-7) continue;
            const auto z=t.point[2]+u*t.depthU+v*t.depthV;
            depth=rear ? std::min(depth,z) : std::max(depth,z);
        }
        return std::isfinite(depth) ? depth : missing;
    }

private:
    static constexpr int side=48;
    struct Triangle {
        XYZ point;
        XY u,v;
        double depthU,depthV;
    };
    XY low_{},high_{};
    std::vector<Triangle> triangles_;
    std::vector<std::vector<std::size_t>> bins_;
    int bin(double p,std::size_t axis) const {
        return std::clamp(int(side*(p-low_[axis])/std::max(high_[axis]-low_[axis],1.e-9)),0,side-1);
    }
};

struct Surface {
    std::string_view name, zone;
    std::size_t sheet;
    std::string garmentRole, side;
    bool neck;
    std::set<std::string> parts, frontParts, backParts, paintedChest, chestLayers;
    bool rearFacing;
    bool conformsToTrunk;
    bool wrapsTrunk;
    FittedDepthChart chart;
    outline::SideCuts cuts;
    Surface(const fit3d::FittedMesh& mesh, const Json& metadata, std::vector<XYZ> points, std::size_t index)
        : name(mesh.name), zone(mesh.zone), sheet(index),
          garmentRole(stringGet(metadata,"garment_role","")), side(stringGet(metadata,"model_side","")),
          neck(metadata.sourceObjectRef().if_contains("head_section_center") != nullptr),
          rearFacing(stringGet(metadata,"outward","")=="rear"),
          conformsToTrunk(get(metadata,"conforms_to_trunk",false).as_bool()),
          wrapsTrunk(get(metadata,"wraps_trunk",false).as_bool()),
          chart(points,mesh.faces),cuts(std::move(points),mesh.faces) {
        for (const auto& mask : {mesh.mask,mesh.frontMask,mesh.reverseMask})
            if (mask) for (const auto& name : mask->names) parts.insert(fit3d::detail::artworkKey(name));
        for (const auto& layer : get(metadata,"painted_chest_layers",Array{}).sourceArrayValue()) {
            const auto key = fit3d::detail::artworkKey(layer.as_string().view());
            parts.insert(key);
            paintedChest.insert(key);
        }
        for (const auto& layer : get(metadata,"chest_layers",Array{}).sourceArrayValue())
            chestLayers.insert(fit3d::detail::artworkKey(layer.as_string().view()));
        if (mesh.frontMask && mesh.reverseMask) {
            for (const auto& name : mesh.frontMask->names) frontParts.insert(fit3d::detail::artworkKey(name));
            for (const auto& name : mesh.reverseMask->names) backParts.insert(fit3d::detail::artworkKey(name));
        }
    }
    double depth(XY p, bool rear) const { return chart.depth(p,rear); }
};

struct Carrier {
    Json target, material;
    std::string name, fittingGroup;
    bool rear, carriesChestRelief;
    std::vector<const Surface*> painted, anatomy;
    bool sharesTrunkProjection{};

    bool conformsToTrunk() const {
        return !rear && !painted.empty() && std::ranges::all_of(painted,[](const Surface* surface) {
            return surface->zone=="chest" || surface->conformsToTrunk;
        });
    }

    // A close-fitting panel can share its carrier's grid without inheriting
    // the skin's shoulder weld. Only a panel with its own fitted surface
    // supplies a front chart. The lining is never a front sample.
    const Surface* fittedGarmentFront() const {
        if (rear || painted.size()!=1 || painted.front()->rearFacing ||
            painted.front()->zone!="costume" || material.sourceObjectRef().if_contains("support_part"))
            return nullptr;
        return painted.front()->conformsToTrunk || stringGet(target,"chart","")=="topwear_waist" ?
            painted.front() : nullptr;
    }

    // The same artwork can cross the waist. Its upper panel still has its
    // own rim even when the apron below it supplies a second depth chart.
    const Surface* garmentRim() const {
        if (rear || material.sourceObjectRef().if_contains("support_part") ||
            stringGet(target,"owner","")!="torso") return nullptr;
        const auto role=stringGet(target,"role","");
        const auto chart=stringGet(target,"chart","");
        if (role=="waistwear" && chart=="topwear_waist") return fittedGarmentFront();
        if (role!="bodice" || (chart!="topwear_front" && !chart.starts_with("chest_volume"))) return nullptr;
        const Surface* panel=nullptr;
        for (const auto* sheet : painted) {
            if (sheet->rearFacing || sheet->zone!="costume" || !sheet->conformsToTrunk) continue;
            // A covering can also contribute to the complete shirt. Use the
            // closest enclosing chart, not both silhouettes at once.
            if (!panel || sheet->chart.area()<panel->chart.area()) panel=sheet;
        }
        return panel;
    }

    const Surface* surface(XY p) const {
        const Surface* selected = nullptr;
        auto nearest = rear ? std::numeric_limits<double>::infinity() : -std::numeric_limits<double>::infinity();
        // A painted shell and its supporting anatomy have different rims.
        // Preserve the shell's own boundary when extending its depth.
        for (const auto* candidate : painted.empty() ? anatomy : painted) {
            // Chest relief is evaluated against the supporting rib cage below.
            // Do not let the relief itself win the base-depth comparison.
            if (carriesChestRelief && !rear && candidate->zone=="chest") continue;
            const auto z = candidate->depth(p,rear);
            if (rear ? z < nearest : z > nearest) {
                selected = candidate;
                nearest = z;
            }
        }
        return selected;
    }

    double depth(const Surface& surface, XY p, bool useRear) const {
        const auto base=surface.depth(p,useRear);
        if (useRear || !carriesChestRelief || !std::isfinite(base)) return base;
        auto z=base;
        for (const auto* candidate : anatomy) {
            if (candidate->zone!="chest") continue;
            const auto front=candidate->depth(p,false);
            if (!(front>base)) continue;
            const auto back=candidate->depth(p,true);
            if (!std::isfinite(back)) continue;
            const auto clearance=std::max(0.,back-base);
            const auto thickness=std::max(0.,front-back);
            // Blend a fitted overhang into the rib cage as its section
            // closes at the rim. At contact, retain the full fitted depth.
            const auto u=thickness/(thickness+clearance);
            z=std::max(z,std::lerp(base,front,u*u*(3.-2.*u)));
        }
        return z;
    }
};

Carrier carrierFor(Json target, Json material, std::span<const Surface> surfaces) {
    const auto owner = nativeString(indexNative(target,"owner"));
    const auto role = nativeString(indexNative(target,"role"));
    const auto chart = nativeString(indexNative(target,"chart"));
    const auto part = nativeString(get(material,"name",""));
    Carrier result{target,material,fit3d::detail::artworkKey(part.view()),
        {},chart.view().find("back")!=std::string_view::npos,
        owner.view()=="torso" && role.view()=="torso" && chart.view()=="body",{},{}};
    const auto limb = owner.view().starts_with("arm:") || owner.view().starts_with("leg:");
    const auto side = limb ? std::toupper(static_cast<unsigned char>(owner.view().back())) : '\0';
    const auto neckline=chart.view()=="neckline";
    const auto back=chart.view()=="attachment:back";
    const auto anatomy = neckline || back || role.view()=="torso" || role.view()=="neck" || role.view()=="arm" ||
        role.view()=="hand" || role.view()=="leg" || role.view()=="foot";
    std::vector<const Surface*> chest;
    for (const auto& surface : surfaces) {
        const auto separatedSide = !surface.side.empty();
        if (limb && separatedSide && surface.side.front()!=side) continue;
        if (!neckline && !back && !result.name.empty() && surface.parts.contains(result.name))
            result.painted.push_back(&surface);
        if (!neckline && !result.rear && surface.paintedChest.contains(result.name)) chest.push_back(&surface);
        if (anatomy && limb && separatedSide && surface.zone=="anatomy") result.anatomy.push_back(&surface);
        if (anatomy && owner.view()=="torso" && (surface.zone=="torso" || (!neckline && !back && surface.zone=="chest")) &&
            (role.view()!="neck" || surface.neck)) result.anatomy.push_back(&surface);
    }
    // The fit distinguishes explicitly drawn bust shapes from the costume
    // shell, even when both reuse the same source layer.
    if (!chest.empty()) {
        result.painted=std::move(chest);
        result.fittingGroup="bust";
    } else {
        // Fit support meshes can reuse the artwork of the layer that covers
        // them. Resolve ownership before forming a shared depth field.
        const bool exposedAnatomy=role.view()=="hand" || role.view()=="neck";
        const auto preferred=[&](const Surface* surface) {
            const bool shell=surface->zone=="costume" || surface->zone=="added";
            return exposedAnatomy ? !shell : shell;
        };
        if (std::ranges::any_of(result.painted,preferred))
            std::erase_if(result.painted,[&](const Surface* surface) { return !preferred(surface); });
        if (result.painted.size()==1 && preferred(result.painted.front()) && !exposedAnatomy)
            result.fittingGroup="shell/"+std::string(result.painted.front()->name);
        else if (!result.painted.empty() || (exposedAnatomy && !result.anatomy.empty()))
            result.fittingGroup="anatomy";
    }
    if (!result.painted.empty() && std::all_of(result.painted.begin(),result.painted.end(),[&](auto surface) {
        return surface->rearFacing ||
            (surface->backParts.contains(result.name) && !surface->frontParts.contains(result.name));
    })) result.rear = true;
    if (result.rear && !result.fittingGroup.empty()) result.fittingGroup+="/rear";
    return result;
}

struct BodyField {
    std::vector<Carrier> carriers;

    double direct(XY p) const {
        const Surface* winning = nullptr;
        bool rear = false, exact = false;
        double z = missing;
        for (const auto& carrier : carriers) {
            if (carrier.sharesTrunkProjection) continue;
            const auto* surface=carrier.surface(p);
            if (!surface) continue;
            const bool painted = surface->parts.contains(carrier.name);
            const auto depth=carrier.depth(*surface,p,carrier.rear);
            if (!winning || (painted && !exact) ||
                (painted==exact && (carrier.rear && rear ? depth<z : depth>z))) {
                winning = surface;
                rear = carrier.rear;
                exact = painted;
                z = depth;
            }
        }
        return z;
    }

};

// A thin piece can cross the fitted surface between every grid vertex.
// Seed the grid from the piece's opaque samples in the same rig frame.
void seedDepthFromArtwork(const BodyField& field,std::span<const Surface> surfaces,
        Matrix partFrame,std::span<const XY> gridPoints,std::span<double> observed) {
    std::vector<double> distances(gridPoints.size(),std::numeric_limits<double>::infinity());
    for (const auto& carrier : field.carriers) {
        if (carrier.sharesTrunkProjection) continue;
        const auto cloud=ngRigPoints(get(carrier.material,"cloud",Array{}));
        std::vector<XY> points;
        points.reserve(cloud.size());
        for (const auto p : cloud) points.push_back(toPlane(partFrame,{p[0],p[1]}));
        std::vector<double> samples;
        samples.reserve(points.size());
        for (const auto p : points) samples.push_back(field.direct(p));
        if (std::ranges::none_of(samples,[](double z) { return std::isfinite(z); })) {
            // Parts with no separate 3D shell follow the fitted surface they
            // cover. Use the actual opaque footprint to choose that surface.
            const auto owner=stringGet(carrier.target,"owner","");
            const auto limb=owner.starts_with("arm:") || owner.starts_with("leg:");
            std::size_t best=0;
            for (const auto& surface : surfaces) {
                if (limb && !surface.side.empty() &&
                    surface.side.front()!=std::toupper(static_cast<unsigned char>(owner.back()))) continue;
                std::vector<double> candidate;
                candidate.reserve(points.size());
                for (const auto p : points) candidate.push_back(surface.depth(p,carrier.rear));
                const auto hits=std::ranges::count_if(candidate,[](double z) { return std::isfinite(z); });
                if (std::size_t(hits)<=best) continue;
                best=std::size_t(hits);
                samples=std::move(candidate);
            }
        }
        for (std::size_t i=0;i<points.size();++i) {
            if (!std::isfinite(samples[i])) continue;
            const auto nearest=std::ranges::min_element(gridPoints,{},[&](XY q) { return distance(q,points[i]); });
            const auto j=std::size_t(nearest-gridPoints.begin());
            const auto d=distance(*nearest,points[i]);
            if (d>=distances[j]) continue;
            distances[j]=d;
            observed[j]=samples[i];
        }
    }
}

std::shared_ptr<DrawNode> gridNode(PuppetRef puppet, std::uint32_t id) {
    auto grid = std::dynamic_pointer_cast<DrawNode>(puppet->findNodeById(id));
    enforceNative(bool(grid),"Missing fitted depth grid",__LINE__);
    return grid;
}

// Only the front artwork can borrow the newly visible part of its own side.
Json contourSections(const Carrier& carrier, Matrix partFrame,
        const std::map<std::uint32_t,Json>& materials,Task task,Array* drawing=nullptr,bool closedFront=false) {
    if (carrier.rear) return Array{};
    const auto size = ngRigNumbers(indexNative(carrier.material,"texture_size"));
    if (size[0]<=1. || size[1]<=1.) return Array{};
    // The outline of a complete volume is measured at the visible ink
    // boundary. Keep the soft alpha fringe in the mesh and the material
    // coverage tests, but do not let it define the height of the volume.
    auto maskSource=carrier.material;
    if (closedFront) {
        const auto solid=get(carrier.material,"alpha_runs_128",Array{});
        if (!solid.sourceArrayValue().empty()) {
            maskSource=Json(carrier.material.sourceObjectRef().duplicate());
            assignNative(maskSource,"alpha_runs_32",solid);
        }
    }
    const auto outline = observation::ngRigAlphaContour(maskSource,task);
    const auto points = ngRigPoints(indexNative(outline,"points"));
    const auto pixel = ngRigNumber(indexNative(outline,"pixel_step"));
    Array sections;
    if (points.empty()) return sections;
    std::vector<bool> hidden(points.size());
    for (const auto& source : get(carrier.material,"outline_dodge_sources",Array{}).sourceArrayValue()) {
        const auto mask=materials.find(uuid(source));
        if (mask==materials.end()) continue;
        compat::Slice<bool> covered;
        observation::ngRigAlphaCoverage(mask->second,points,
            compat::RetainedString::fromStaticLiteral("alpha_runs_128"),&covered);
        for (std::size_t i=0;i<covered.size();++i) hidden[i]=hidden[i] || covered[i];
    }
    // Build both curves in one rig frame. Using a separate triangle normal
    // at each pixel would couple a horizontal turn to the hem height.
    std::vector<outline::Pixel> pixels;
    pixels.reserve(points.size());
    for (std::size_t i=0;i<points.size();++i)
        pixels.push_back({toPlane(partFrame,{points[i][0],points[i][1]}),hidden[i]});
    const auto origin=toPlane(partFrame,{});
    const auto rigPixel=std::min(distance(origin,toPlane(partFrame,{pixel,0.})),
        distance(origin,toPlane(partFrame,{0.,pixel})));
    const auto spanOf=[&](unsigned axis) {
        const auto [a,b]=std::ranges::minmax_element(pixels,{},[axis](const auto& p) { return p.position[axis]; });
        return b->position[axis]-a->position[axis];
    };
    const auto band=std::min(spanOf(0),spanOf(1))/4.;
    if (!(band>0. && rigPixel>0.)) return sections;
    const auto radius=std::max(rigPixel*2.,band);
    const auto stride=std::max(rigPixel,radius/8.);
    if (drawing && closedFront) {
        // A horizontal edge can be invisible to the lateral scan. Follow
        // all its material samples, including points between the two ends
        // of the same row. Side exposure below still uses horizontal cuts.
        for (const auto& pixel : pixels) if (!pixel.hidden) {
            drawing->append(pixel.position[0]);
            drawing->append(pixel.position[1]);
        }
    } else if (drawing) {
        for (const auto& knot : outline::curves(pixels,rigPixel,rigPixel)) {
            if (!knot.normal[0]) continue;
            drawing->append(knot.point[0]);
            drawing->append(knot.point[1]);
        }
    }
    for (const auto& [edge,normal] : outline::curves(pixels,rigPixel,stride)) {
        if (normal[0]==0.) continue;
        const Surface* surface=nullptr;
        for (const auto step : {std::min(rigPixel*2.,radius/3.),radius/3.,radius/2.}) {
            if ((surface=carrier.surface(add(edge,normal,-step)))) break;
        }
        if (!surface) continue;
        const auto tolerance=std::max(3.*rigPixel,radius*.16);
        const auto path=surface->cuts.trace(edge,normal[0],tolerance);
        if (path.empty()) continue;
        Array samples;
        for (const auto& v : path) samples.append(array({v[0],v[1],v[2]}));
        Json section = Object{};
        assignNative(section,"radius",radius);
        assignNative(section,"spacing",stride);
        assignNative(section,"pixel",rigPixel);
        assignNative(section,"sheet",surface->sheet);
        assignNative(section,"plane",array({edge[0],edge[1],normal[0],normal[1]}));
        assignNative(section,"side_path",samples);
        sections.append(section);
    }
    return sections;
}

void writeDepths(const std::shared_ptr<DrawNode>& grid, const compat::Slice<float>& depth) {
    auto write = createNativeObject<commands::depth::map::SetDepthsCommand>();
    write->target = grid;
    write->depths = depth;
    const auto result = commandSource([&] { return write; },[&] { return editorContext(); });
    enforceNativeLazy(result->succeeded,[&] { return result->message; },__LINE__);
}

// A drawn chest and the fabric covering the same lobe can also contribute
// to a much longer costume shell. Resolve the small shared region before
// splitting by shell, while both layers still belong to the same domain.
void bindChestCoverings(BodyField& field) {
    const auto alpha=compat::RetainedString::fromStaticLiteral("alpha_runs_32");
    for (auto& cover : field.carriers) {
        const auto chart=stringGet(cover.target,"chart","");
        if (!chart.starts_with("chest_volume") || cover.rear || cover.conformsToTrunk() ||
                cover.material.sourceObjectRef().if_contains("receiver") ||
                cover.material.sourceObjectRef().if_contains("support_part")) continue;
        const auto cloud=ngRigPoints(get(cover.material,"cloud",Array{}));
        if (cloud.empty()) continue;
        const Carrier* host=nullptr;
        double best=0.;
        for (const auto& skin : field.carriers) {
            if (stringGet(skin.target,"chart","")!=chart || !skin.conformsToTrunk() ||
                    skin.material.sourceObjectRef().if_contains("support_part") ||
                    skin.material.sourceObjectRef().if_contains("receiver")) continue;
            const auto points=ngRigPoints(get(skin.material,"cloud",Array{}));
            if (points.empty()) continue;
            const auto covered=observation::ngRigAlphaCoverage(cover.material,points,alpha,nullptr);
            const auto supported=observation::ngRigAlphaCoverage(skin.material,cloud,alpha,nullptr);
            // Reject a strap, a highlight, or an entire garment that happens
            // to pass over the chest. Both footprints must describe the lobe.
            if (covered<.9 || supported<.75 || covered+supported<=best) continue;
            best=covered+supported;
            host=&skin;
        }
        if (!host) continue;
        cover.painted=host->painted;
        cover.anatomy=host->anatomy;
        cover.fittingGroup=host->fittingGroup;
        assignNative(cover.material,"support_part",indexNative(host->target,"part"));
        assignNative(cover.material,"semantic_source","covered_chest_surface");
    }
}

void separateFittedSurfaces(std::map<std::uint32_t,BodyField>& fields, const PuppetRef& puppet,
        const std::shared_ptr<RigRoot>& root) {
    using Grid = nicxlive::core::nodes::GridDeformer;
    using NodeRef = std::shared_ptr<nicxlive::core::nodes::Node>;
    using commands::node::node::AddNodeCommandT;
    std::map<std::uint32_t,BodyField> separated;
    for (auto& [id,field] : fields) {
        // Prefer the physical panel selected during classification when a
        // trim also contributes to the aggregate garment silhouette. Keep an
        // independent fitted shell (for example a hanging cord) independent.
        for (auto& carrier:field.carriers) {
            const auto source=stringGet(carrier.material,"semantic_source","");
            const bool attached=source=="garment_print_support" || source=="garment_fastening_support" ||
                source=="chest_surface_attachment";
            if (!attached && (source!="garment_family_contact" ||
                    carrier.fittingGroup.starts_with("shell/") || carrier.fittingGroup=="bust")) continue;
            const auto support=uuid(indexNative(carrier.material,"support_part"));
            const auto panel=std::ranges::find_if(field.carriers,[&](const Carrier& candidate) {
                return uuid(indexNative(candidate.target,"part"))==support;
            });
            if (panel==field.carriers.end()) continue;
            if (attached) {
                carrier.rear=panel->rear;
                carrier.anatomy=panel->anatomy;
                carrier.painted=panel->painted;
                carrier.fittingGroup=panel->fittingGroup;
                continue;
            }
            if (panel->rear!=carrier.rear ||
                    !panel->fittingGroup.starts_with("shell/") || panel->painted.size()!=1) continue;
            carrier.painted=panel->painted;
            carrier.fittingGroup=panel->fittingGroup;
        }
        std::map<std::string,std::set<std::string>> groupsForRole;
        std::map<std::string,std::set<const Surface*>> supportForGroup;
        for (const auto& carrier : field.carriers) {
            if (carrier.fittingGroup.empty()) continue;
            groupsForRole[stringGet(carrier.target,"role","")].insert(carrier.fittingGroup);
            supportForGroup[carrier.fittingGroup].insert(carrier.painted.begin(),carrier.painted.end());
        }
        for (auto& carrier : field.carriers) {
            if (!carrier.fittingGroup.empty()) continue;
            const auto role=stringGet(carrier.target,"role","");
            const auto group=groupsForRole.find(role);
            if (group==groupsForRole.end() || group->second.size()!=1) continue;
            carrier.fittingGroup=*group->second.begin();
            const auto& support=supportForGroup.at(carrier.fittingGroup);
            carrier.painted.assign(support.begin(),support.end());
        }
        // The body grid carrying the head attachment is continuous at the
        // neckline. Its attachment is baked from that same surface.
        if (std::ranges::any_of(field.carriers,[](const Carrier& carrier) {
                return stringGet(carrier.target,"role","")=="neck";
            })) continue;
        const auto original=std::dynamic_pointer_cast<Grid>(puppet->findNodeById(id));
        const auto parent=original->parentPtr();
        std::map<NodeRef,std::vector<Carrier*>> units;
        for (auto& carrier : field.carriers) {
            const auto part=puppet->findNodeById(uuid(indexNative(carrier.target,"part")));
            auto unit=part;
            while (unit && unit->parentPtr()!=original) unit=unit->parentPtr();
            if (unit) units[unit].push_back(&carrier);
        }
        std::map<std::string,std::vector<NodeRef>> groups;
        for (const auto& [unit,carriers] : units) {
            const auto& key=carriers.front()->fittingGroup;
            const bool common=std::ranges::all_of(carriers,[&](const Carrier* carrier) {
                return carrier->fittingGroup==key;
            });
            groups[common ? key : std::string{}].push_back(unit);
        }
        if (groups.size()<2) continue;
        auto retained=groups.find("");
        if (retained==groups.end()) retained=std::ranges::max_element(groups,{},[](const auto& group) {
            return group.second.size();
        });
        const auto bindingIndex=root->findBindingIndex(id);
        enforceNative(bindingIndex>=0,"Fitted depth grid needs its original bone binding",__LINE__);
        const auto binding=root->bindings[static_cast<std::size_t>(bindingIndex)];
        for (const auto& [key,moving] : groups) {
            if (key==retained->first) continue;
            auto grid=std::dynamic_pointer_cast<Grid>(createSourceNode([&] {
                return createNativeObject<AddNodeCommandT<true>>(
                    compat::RetainedString::fromStaticLiteral("GridDeformer"),
                    compat::RetainedString::fromStaticLiteral("::AutoRig"));
            },[&] { return editorContext({parent}); }));
            enforceNative(bool(grid),"Could not allocate fitted surface grid",__LINE__);
            grid->setName(nativeText({original->getName().view(),"/",key}).toNullableString());
            grid->localTransform=original->localTransform;
            grid->relZSort()=original->relZSort();
            grid->translateChildren=original->translateChildren;
            grid->setGridAxes(original->axisX,original->axisY);
            grid->switchDynamic(original->dynamic);
            grid->transformChanged();
            // Merging a sibling removes bone sources in place. Each fitted grid
            // must own the arrays and influence weights it can edit.
            auto copy=binding;
            copy.targetUuid=grid->getUUID();
            copy.sourceBoneUuids=binding.sourceBoneUuids.duplicate();
            copy.sourceSettings=binding.sourceSettings.duplicate();
            copy.influenceRule.multipliersByBoneUuid.reset();
            for (const auto& [bone,weight] : binding.influenceRule.multipliersByBoneUuid.entries())
                copy.influenceRule.multipliersByBoneUuid[bone]=weight;
            *root->getOrCreateBinding(grid,copy.targetKind)=std::move(copy);
            auto& subgroup=separated[grid->getUUID()];
            for (const auto& unit : moving) {
                moveFittedSurfaceUnit(unit,grid);
                for (const auto* carrier : units.at(unit)) {
                    subgroup.carriers.push_back(*carrier);
                    assignNative(subgroup.carriers.back().target,"grid",grid->getUUID());
                }
            }
        }
        std::set<std::uint32_t> moved;
        for (const auto& [key,moving] : groups) if (key!=retained->first)
            for (const auto& unit : moving) for (const auto* carrier : units.at(unit))
                moved.insert(uuid(indexNative(carrier->target,"part")));
        std::erase_if(field.carriers,[&](const Carrier& carrier) {
            return moved.contains(uuid(indexNative(carrier.target,"part")));
        });
    }
    if (separated.empty()) return;
    fields.merge(separated);
    puppet->root->build();
    puppet->rescanNodes();
}

NodeRef fittedSurfaceParent(const NodeRef& grid,const std::map<std::uint32_t,BodyField>& fields) {
    auto parent=grid->parentPtr();
    for (auto ancestor=parent;ancestor;ancestor=ancestor->parentPtr()) {
        if (std::dynamic_pointer_cast<nicxlive::core::nodes::Composite>(ancestor)) break;
        if (fields.contains(ancestor->getUUID())) parent=ancestor->parentPtr();
    }
    return parent;
}

std::set<std::uint32_t> shareFittedSurfaceGrids(std::map<std::uint32_t,BodyField>& fields,
        const PuppetRef& puppet, const std::shared_ptr<RigRoot>& root,
        const std::set<std::uint32_t>& sourceGrids) {
    struct Sheet {
        std::shared_ptr<Grid> grid;
        double coverage;
    };
    std::map<std::tuple<std::uint32_t,const Surface*,bool>,std::vector<Sheet>> sheets;
    std::map<std::uint32_t,std::vector<std::shared_ptr<Grid>>> torsoGrids,contactLayers;
    for (const auto& [id,field] : fields) {
        if (field.carriers.empty() || sourceGrids.contains(id) || root->findBindingIndex(id)<0) continue;
        const auto& first=field.carriers.front();
        const auto grid=std::dynamic_pointer_cast<Grid>(puppet->findNodeById(id));
        if (!grid || !grid->parentPtr() || !grid->hasValidGrid()) continue;
        const auto parent=grid->parentPtr()->getUUID();
        if (std::ranges::any_of(field.carriers,[](const Carrier& carrier) {
                return carrier.carriesChestRelief && !carrier.rear;
            })) {
            torsoGrids[fittedSurfaceParent(grid,fields)->getUUID()].push_back(grid);
            continue;
        }
        const bool followsTorso=std::ranges::all_of(field.carriers,&Carrier::conformsToTrunk);
        const bool commonShell=first.painted.size()==1 && first.fittingGroup.starts_with("shell/") &&
            std::ranges::all_of(field.carriers,[&](const Carrier& carrier) {
                return carrier.painted==first.painted && carrier.rear==first.rear;
            });
        if (!followsTorso && !commonShell) continue;
        std::size_t paintedChildren=0;
        bool singleSheet=true;
        for (auto child : grid->childrenList()) {
            if (std::dynamic_pointer_cast<nicxlive::core::nodes::Part>(child)) ++paintedChildren;
            else if (child->typeId()!="Node" || !child->childrenList().empty()) singleSheet=false;
        }
        if (!singleSheet || paintedChildren!=field.carriers.size()) continue;
        double coverage=0.;
        for (const auto& carrier : field.carriers) {
            const auto part=std::dynamic_pointer_cast<nicxlive::core::nodes::Part>(
                puppet->findNodeById(uuid(indexNative(carrier.target,"part"))));
            if (!part || part->parentPtr()!=grid || stringGet(carrier.target,"owner","")!="torso") {
                singleSheet=false;
                break;
            }
            if (get(carrier.material,"outline_clip_visible",false).as_bool()) continue;
            const auto runs=get(carrier.material,"alpha_runs_32",Array{}).sourceArrayValue();
            for (std::size_t i=1;i<runs.size();i+=2) coverage+=ngRigNumber(runs[i]);
        }
        if (!singleSheet || coverage<=0.) continue;
        if (followsTorso) contactLayers[fittedSurfaceParent(grid,fields)->getUUID()].push_back(grid);
        if (commonShell) sheets[{parent,first.painted.front(),first.rear}].push_back({grid,coverage});
    }

    const auto merge=[&](const std::shared_ptr<Grid>& grid,const std::shared_ptr<Grid>& main,
            bool followsTorso) {
        const auto id=grid->getUUID(),mainId=main->getUUID();
        std::vector<NodeRef> children;
        for (auto child : grid->childrenList()) children.push_back(child);
        for (const auto& child : children) moveFittedSurfaceUnit(child,main);
        for (auto& carrier : fields.at(id).carriers) {
            assignNative(carrier.target,"grid",mainId);
            carrier.sharesTrunkProjection=followsTorso;
            fields.at(mainId).carriers.push_back(std::move(carrier));
        }
        const auto bindingIndex=root->findBindingIndex(id);
        const auto bones=root->bindings[static_cast<std::size_t>(bindingIndex)].sourceBoneUuids.duplicate();
        for (const auto bone : bones)
            root->removeBoneSource(grid,
                std::dynamic_pointer_cast<ext::nodes::ExDepthBone>(puppet->findNodeById(bone)));
        const auto removed=commandSource([&] {
            return createNativeObject<commands::node::node::DeleteNodeCommand>(true);
        },
        [&] { return editorContext({grid}); });
        enforceNativeLazy(removed->succeeded,[&] { return removed->message; },__LINE__);
        fields.erase(id);
    };
    bool mergedTorso=false;
    for (const auto& [parent,layers] : contactLayers) {
        const auto found=torsoGrids.find(parent);
        if (found==torsoGrids.end() || found->second.size()!=1) continue;
        const auto& main=found->second.front();
        const auto fromWorld=inverse(main->transform().matrix());
        const auto covers=[&](const std::shared_ptr<Grid>& layer) {
            const auto binding=root->findBindingIndex(layer->getUUID());
            const auto base=root->findBindingIndex(main->getUUID());
            if (layer->dynamic!=main->dynamic ||
                !std::ranges::equal(root->bindings[binding].sourceBoneUuids,
                    root->bindings[base].sourceBoneUuids)) return false;
            for (const auto& carrier : fields.at(layer->getUUID()).carriers) {
                const auto part=std::dynamic_pointer_cast<nicxlive::core::nodes::Part>(
                    puppet->findNodeById(uuid(indexNative(carrier.target,"part"))));
                const auto toMain=fromWorld*part->transform().matrix();
                for (const auto v : part->getVertices()) {
                    const auto p=toPlane(toMain,{v.x,v.y});
                    if (p[0]<main->axisX[0] || p[0]>main->axisX[main->cols()-1] ||
                        p[1]<main->axisY[0] || p[1]>main->axisY[main->rows()-1]) return false;
                }
            }
            return true;
        };
        // The anatomical grid already contains the fitted chest relief.
        // Its contact layers share that surface in the image projection.
        for (const auto& layer : layers) if (covers(layer)) {
            merge(layer,main,true);
            mergedTorso=true;
        }
    }
    std::set<std::uint32_t> shared;
    for (auto& [key,sheet] : sheets) {
        std::erase_if(sheet,[&](const Sheet& entry) { return !fields.contains(entry.grid->getUUID()); });
        if (sheet.size()<2) continue;
        // The largest painted panel supplies the binding for the shell.
        const auto main=std::ranges::max_element(sheet,{},&Sheet::coverage)->grid;
        for (const auto& entry : sheet)
            if (entry.grid!=main) merge(entry.grid,main,false);
        shared.insert(main->getUUID());
    }
    if (!shared.empty() || mergedTorso) {
        puppet->root->build();
        puppet->rescanNodes();
    }
    return shared;
}

Json isolateFittedSurfaceGrids(const std::map<std::uint32_t,BodyField>& fields,const PuppetRef& puppet) {
    std::map<NodeRef,NodeRef> moves;
    for (const auto& [id,field] : fields) {
        if (std::ranges::none_of(field.carriers,[](const Carrier& carrier) {
                return !carrier.painted.empty() || !carrier.anatomy.empty();
            })) continue;
        if (std::ranges::any_of(field.carriers,[](const Carrier& carrier) {
                return stringGet(carrier.target,"role","")=="neck";
            })) continue;
        const auto grid=puppet->findNodeById(id);
        const auto parent=fittedSurfaceParent(grid,fields);
        if (parent!=grid->parentPtr()) moves.emplace(grid,parent);
    }
    Json parents=Object{};
    if (moves.empty()) return parents;
    // Each grid projects from the same neutral rig frame. Applying a parent
    // surface's projection to another bound grid would deform it twice.
    for (const auto& [grid,parent] : moves) {
        moveFittedSurfaceUnit(grid,parent);
        assignNative(parents,nativeNumber(grid->getUUID()),parent->getUUID());
    }
    puppet->root->build();
    puppet->rescanNodes();
    return parents;
}

bool trimGridToArtwork(const std::shared_ptr<Grid>& grid,bool extend=false) {
    const auto worldToGrid=inverse(grid->transform().matrix());
    XY low{std::numeric_limits<double>::infinity(),std::numeric_limits<double>::infinity()};
    XY high{-low[0],-low[1]};
    const auto gather=[&](auto&& visit,const NodeRef& node) -> bool {
        if (const auto part=std::dynamic_pointer_cast<nicxlive::core::nodes::Part>(node)) {
            const auto partToGrid=worldToGrid*part->transform().matrix();
            const auto vertices=part->getVertices();
            for (std::size_t i=0;i<vertices.size();++i) {
                const auto p=vertices.at(i);
                const auto q=toPlane(partToGrid,{p.x,p.y});
                for (std::size_t axis=0;axis<2;++axis) {
                    low[axis]=std::min(low[axis],q[axis]);
                    high[axis]=std::max(high[axis],q[axis]);
                }
            }
        } else if (std::dynamic_pointer_cast<DrawNode>(node)) {
            return false; // This grid also drives a nested deformation domain.
        }
        for (auto child : node->childrenList()) if (!visit(visit,child)) return false;
        return true;
    };
    for (auto child : grid->childrenList()) if (!gather(gather,child)) return false;
    if (!std::isfinite(low[0])) return false;

    // Retain the original sampling lattice and one guard cell on each side.
    const auto slice=[&](const auto& axis,double lo,double hi) {
        std::vector<float> points(axis.begin(),axis.end());
        if (extend && lo<axis[0]) {
            const auto step=axis[1]-axis[0];
            const auto count=static_cast<std::size_t>(std::ceil((axis[0]-lo)/step))+1;
            std::vector<float> prefix;
            for (auto i=count;i>0;--i) prefix.push_back(axis[0]-i*step);
            points.insert(points.begin(),prefix.begin(),prefix.end());
        }
        if (extend && hi>axis[axis.size()-1]) {
            const auto end=axis[axis.size()-1],step=end-axis[axis.size()-2];
            const auto count=static_cast<std::size_t>(std::ceil((hi-end)/step))+1;
            for (std::size_t i=1;i<=count;++i) points.push_back(end+i*step);
        }
        const auto lower=std::upper_bound(points.begin(),points.end(),lo);
        const auto upper=std::lower_bound(points.begin(),points.end(),hi);
        const auto first=std::max<std::ptrdiff_t>(0,lower-points.begin()-2);
        const auto last=std::min<std::ptrdiff_t>(points.size(),upper-points.begin()+2);
        return std::vector<float>(points.begin()+first,points.begin()+last);
    };
    const auto xs=slice(grid->axisX,low[0],high[0]);
    const auto ys=slice(grid->axisY,low[1],high[1]);
    if (std::ranges::equal(xs,grid->axisX) && std::ranges::equal(ys,grid->axisY)) return false;
    setRigGridAxes(grid, xs, ys);
    return true;
}

void appendGarmentAttachments(const Json& state,const RigTargets& boneTargets,Array& pairs,Array& layeredContacts,
        const std::map<std::uint32_t,BodyField>& fields,
        const PuppetRef& puppet,const std::shared_ptr<RigRoot>& rig,Matrix puppetToRig,Task task) {
    enum class Garment { hood,jacket,sleeve };
    struct Artwork {
        const Carrier* carrier;
        std::uint32_t grid;
        Json material;
        compat::Slice<contracts::Point2> cloud;
        std::array<double,4> bounds;
        Garment kind;
        double paintedArea{};
    };
    std::vector<Artwork> artwork;
    for (const auto& [id,field] : fields) for (const auto& carrier : field.carriers) {
        if (!carrier.material.sourceObjectRef().if_contains("alpha_runs_32") ||
            get(carrier.material,"outline_clip_visible",false).as_bool()) continue;
        const auto hasRole = [&](std::string_view role) {
            return std::ranges::any_of(carrier.painted,[&](const Surface* s) { return s->garmentRole==role; });
        };
        const bool hood=hasRole("hood"), jacket=hasRole("jacket"), sleeve=hasRole("sleeve");
        if (!hood && !jacket && !sleeve) continue;
        const auto part=std::dynamic_pointer_cast<nicxlive::core::nodes::Part>(
            puppet->findNodeById(uuid(indexNative(carrier.target,"part"))));
        if (!part) continue;
        const auto image=viewport::vertex::automesh::common::getAlphaInput(part);
        if (!image.img || image.w<=0 || image.h<=0) continue;
        // Use the actual post-layout Part transform, in the same frame as Welding.
        const auto mapping=rootTextureMapping(part);
        auto cloud=observation::ngRigTextureSupport(image.img->data(),image.w,image.h,mapping,3000,task);
        if (cloud.empty()) continue;
        Artwork entry{&carrier,id,Json(carrier.material.sourceObjectRef().duplicate()),std::move(cloud),
            {INFINITY,INFINITY,-INFINITY,-INFINITY},hood ? Garment::hood : jacket ? Garment::jacket : Garment::sleeve};
        if (entry.kind==Garment::sleeve) {
            const auto runs=indexNative(entry.material,"alpha_runs_32").sourceArrayValue();
            const auto p=toRoot(part,0.,0.),x=toRoot(part,1.,0.),y=toRoot(part,0.,1.);
            const auto area=std::abs((x[0]-p[0])*(y[1]-p[1])-(x[1]-p[1])*(y[0]-p[0]));
            for (std::size_t i=1;i<runs.size();i+=2) entry.paintedArea+=area*ngRigUnsigned(runs[i]);
        }
        assignNative(entry.material,"source_root_mapping",mapping);
        for (const auto p : entry.cloud) for (std::size_t axis=0;axis<2;++axis) {
            entry.bounds[axis]=std::min(entry.bounds[axis],p[axis]);
            entry.bounds[axis+2]=std::max(entry.bounds[axis+2],p[axis]);
        }
        artwork.push_back(std::move(entry));
    }
    std::map<std::uint32_t,const Artwork*> sleeveBase;
    for (const auto& panel : artwork) if (panel.kind==Garment::sleeve) {
        auto& current=sleeveBase[panel.grid];
        if (!current || panel.paintedArea>current->paintedArea) current=&panel;
    }
    const auto alpha=compat::RetainedString::fromStaticLiteral("alpha_runs_32");
    const auto rigPoint=[&](const auto& point) {
        const auto p=toRoot(rig,point.x,point.y);
        return XY{p[0],p[1]};
    };
    const auto gridStep=[&](std::uint32_t id) {
        const auto grid=std::dynamic_pointer_cast<Grid>(puppet->findNodeById(id));
        const auto origin=toRoot(grid,0.,0.);
        const auto step=toRoot(grid,(grid->axisX[grid->cols()-1]-grid->axisX[0])/(grid->cols()-1),
            (grid->axisY[grid->rows()-1]-grid->axisY[0])/(grid->rows()-1));
        return std::hypot(step[0]-origin[0],step[1]-origin[1]);
    };
    for (const auto& receiving : artwork) {
        const bool sleeve=receiving.kind==Garment::sleeve;
        const auto id=indexNative(receiving.carrier->target,"part");
        if (receiving.kind==Garment::jacket) continue;
        std::optional<std::array<XY,2>> upperArm;
        std::optional<XY> wrist;
        char side='\0';
        if (sleeve) {
            const auto owner=stringGet(receiving.carrier->target,"owner","");
            if (owner != "arm:l" && owner != "arm:r" && owner != "arm:L" && owner != "arm:R") continue;
            side=std::toupper(static_cast<unsigned char>(owner.back()));
            const auto upper = rigBone(rig,boneTargets,side == 'L' ? "rig/bone/elbow.L" : "rig/bone/elbow.R");
            const auto lower = rigBone(rig,boneTargets,side == 'L' ? "rig/bone/wrist.L" : "rig/bone/wrist.R");
            const auto hand = rigBone(rig,boneTargets,side == 'L' ? "rig/bone/hand_tip.L" : "rig/bone/hand_tip.R");
            enforceNative(lower->parentPtr()==upper && hand->parentPtr()==lower,"Inconsistent arm chain",__LINE__);
            // Fitting can move a child joint independently of its parent's drawn tip.
            const auto joint=[&](const auto& bone) {
                return rigPoint(commands::depth::bone::detail::depthBoneNodeRestPosition(rig,bone));
            };
            upperArm=std::array{joint(upper),joint(lower)};
            wrist=joint(hand);
            if (distance((*upperArm)[0],(*upperArm)[1])<=1.e-6) continue;
        }
        if (sleeve && sleeveBase.at(receiving.grid)!=&receiving) {
            const auto& base=*sleeveBase.at(receiving.grid);
            compat::Slice<bool> overlap;
            const auto coverage=observation::ngRigAlphaCoverage(base.material,receiving.cloud,alpha,&overlap);
            if (coverage<=0.) continue;
            std::array<double,4> painted{INFINITY,INFINITY,-INFINITY,-INFINITY};
            for (std::size_t i=0;i<overlap.size();++i) if (overlap[i]) {
                const auto p=receiving.cloud[i];
                for (std::size_t axis=0;axis<2;++axis) {
                    painted[axis]=std::min(painted[axis],p[axis]);
                    painted[axis+2]=std::max(painted[axis+2],p[axis]);
                }
            }
            const auto region=array({painted[0],painted[1],painted[2],painted[3]});
            const auto parent=indexNative(base.carrier->target,"part");
            Json contact=Object{};
            assignNative(contact,"part",id);
            assignNative(contact,"contact_surface",parent);
            assignNative(contact,"painted_contact",region);
            const auto [shoulder,elbow]=*upperArm;
            const auto arm=add(elbow,shoulder,-1.);
            if (coverage>=.5 && std::ranges::all_of(receiving.cloud,[&](const auto& p) {
                    return dot(add({p[0],p[1]},elbow,-1.),arm)<=0.;
                })) assignNative(contact,"coherent_attachment",true);
            layeredContacts.append(contact);
            if (!wrist || coverage<.5) continue;
            const auto forearm=add(*wrist,(*upperArm)[1],-1.);
            const auto station=[&](const auto& p) { return dot({p[0],p[1]},forearm); };
            const auto end=station(*std::ranges::max_element(base.cloud,{},station));
            const auto [first,last]=std::ranges::minmax_element(receiving.cloud,{},station);
            if (station(*first)>=end || station(*last)<=end) continue;
            // A cuff spans the end of the sleeve. Its seam must remain
            // coincident while the two pieces' physics drivers move.
            Json pair=Object{};
            assignNative(pair,"kind","garment_attachment");
            assignNative(pair,"source",id);
            assignNative(pair,"target",parent);
            assignNative(pair,"matching",true);
            assignNative(pair,"seam_region",region);
            assignNative(pair,"same_grid_contact",true);
            pairs.append(pair);
            continue;
        }
        const auto& a=receiving.bounds;
        const auto cell=gridStep(receiving.grid);
        struct Contact {
            const Artwork* support;
            std::array<double,4> box;
            std::size_t hits;
            compat::Slice<contracts::Point2> seam;
        };
        std::vector<Contact> contacts;
        for (const auto& other : artwork) {
            ngRigCheckpoint(task);
            if (other.kind!=Garment::jacket || receiving.grid==other.grid) continue;
            if (sleeve && std::ranges::any_of(other.carrier->painted,[&](const Surface* surface) {
                    return surface->garmentRole=="jacket" && !surface->side.empty() && surface->side.front()!=side;
                })) continue;
            const auto& b=other.bounds;
            const auto left=std::max(a[0],b[0]),right=std::min(a[2],b[2]);
            const auto top=std::max(a[1],b[1]),bottom=std::min(a[3],b[3]);
            if (left>=right || top>=bottom) continue;
            compat::Slice<contracts::Point2> trial;
            for (const auto p : receiving.cloud) {
                if (p[0]<left || p[0]>right || p[1]<top || p[1]>bottom) continue;
                if (upperArm) {
                    const auto [shoulder,elbow]=*upperArm;
                    const auto arm=add(elbow,shoulder,-1.);
                    if (dot(add({p[0],p[1]},elbow,-1.),arm)>0.) continue;
                }
                trial.append(p);
            }
            compat::Slice<bool> overlap;
            observation::ngRigAlphaCoverage(other.material,trial,alpha,&overlap);
            Contact contact{&other,{INFINITY,INFINITY,-INFINITY,-INFINITY},0,{}};
            // A projected overlap down the inside of the arm is not a seam.
            // Only join the proximal edge of the sleeve, leaving room for
            // the cloth to follow its own arm before reaching the elbow.
            XY axis{};
            double limit=INFINITY;
            if (upperArm) {
                const auto [shoulder,elbow]=*upperArm;
                axis=add({},add(elbow,shoulder,-1.),1./distance(shoulder,elbow));
                double first=INFINITY;
                for (std::size_t i=0;i<trial.size();++i) if (overlap[i])
                    first=std::min(first,dot({trial[i][0],trial[i][1]},axis));
                const auto end=dot(elbow,axis);
                if (end-first<=cell) continue;
                limit=first+std::min(2.*cell,.5*(end-first));
            }
            for (std::size_t i=0;i<trial.size();++i) {
                const auto p=trial[i];
                if (!overlap[i] || dot({p[0],p[1]},axis)>limit) continue;
                if (upperArm) contact.seam.append(p);
                for (std::size_t axis=0;axis<2;++axis) {
                    contact.box[axis]=std::min(contact.box[axis],p[axis]);
                    contact.box[axis+2]=std::max(contact.box[axis+2],p[axis]);
                }
                ++contact.hits;
            }
            if (contact.hits>=3) contacts.push_back(contact);
        }
        std::ranges::stable_sort(contacts,std::greater{},&Contact::hits);
        std::vector<std::array<double,4>> assigned;
        for (auto contact : contacts) {
            for (std::size_t i=0;i<4;++i) contact.box[i]+=(i<2 ? -.5 : .5)*cell;
            if (std::ranges::any_of(assigned,[&](const auto& box) {
                    return box[0]<=contact.box[2] && contact.box[0]<=box[2] &&
                        box[1]<=contact.box[3] && contact.box[1]<=box[3];
                })) continue;
            assigned.push_back(contact.box);
            Array region;
            for (const auto p : contact.box) region.append(p);
            Json pair=Object{};
            assignNative(pair,"kind","garment_attachment");
            // Welding gives the target full authority. The sleeve carries the
            // arm motion into the jacket, which in turn supports the hood.
            const auto jacket=indexNative(contact.support->carrier->target,"part");
            assignNative(pair,"source",sleeve ? jacket : id);
            assignNative(pair,"target",sleeve ? id : jacket);
            assignNative(pair,"matching",true);
            assignNative(pair,"seam_region",region);
            if (sleeve) {
                assignNative(pair,"sleeve_join",true);
                assignNative(pair,"rim_points",ngRigPointsJson(contact.seam));
                assignNative(pair,"rim_radius",.5*cell);
            }
            pairs.append(pair);
        }
    }
    for (const auto& rear : artwork) {
        if (rear.kind!=Garment::hood || !rear.carrier->rear) continue;
        const auto shell=std::ranges::find_if(rear.carrier->painted,[](const Surface* s) { return s->garmentRole=="hood"; });
        if (shell==rear.carrier->painted.end()) continue;
        const auto cell=gridStep(rear.grid);
        const auto depthLimit=distance(toPlane(puppetToRig,{}),toPlane(puppetToRig,{cell,0.}));
        compat::Slice<contracts::Point2> rim;
        compat::Slice<contracts::Point2> probes;
        std::vector<bool> closesInDepth;
        const auto spacing=.5*cell;
        for (const auto p : rear.cloud) for (const auto offset : {XY{spacing,0.},XY{-spacing,0.},
                XY{0.,spacing},XY{0.,-spacing}})
            probes.append(contracts::Point2{p[0]+offset[0],p[1]+offset[1]});
        compat::Slice<bool> rearProbe;
        observation::ngRigAlphaCoverage(rear.material,probes,alpha,&rearProbe);
        compat::Slice<contracts::Point2> rimProbes;
        std::vector<std::array<bool,4>> outsideRear;
        for (std::size_t i=0;i<rear.cloud.size();++i) {
            const auto p=rear.cloud[i];
            const auto section=toPlane(puppetToRig,{p[0],p[1]});
            const auto a=(*shell)->depth(section,false),b=(*shell)->depth(section,true);
            const bool closed=std::isfinite(a) && std::isfinite(b) && a-b<=depthLimit;
            std::array<bool,4> outside{};
            for (std::size_t k=0;k<outside.size();++k) outside[k]=!rearProbe[i*4+k];
            if (!closed && std::ranges::none_of(outside,[](bool value) { return value; })) continue;
            rim.append(p);
            closesInDepth.push_back(closed);
            outsideRear.push_back(outside);
            for (std::size_t k=0;k<outside.size();++k) rimProbes.append(probes[i*4+k]);
        }
        std::vector<std::pair<std::size_t,Json>> joins;
        for (const auto& front : artwork) {
            if (front.kind!=Garment::hood || front.carrier->rear ||
                std::ranges::find(front.carrier->painted,*shell)==front.carrier->painted.end())
                continue;
            ngRigCheckpoint(task);
            compat::Slice<bool> overlap;
            if (observation::ngRigAlphaCoverage(front.material,rim,alpha,&overlap)<=0.) continue;
            compat::Slice<bool> frontProbe;
            observation::ngRigAlphaCoverage(front.material,rimProbes,alpha,&frontProbe);
            compat::Slice<contracts::Point2> section;
            std::array<double,4> region{INFINITY,INFINITY,-INFINITY,-INFINITY};
            for (std::size_t i=0;i<overlap.size();++i) if (overlap[i]) {
                // The artwork can retain a shared outer edge where depth
                // ordering offsets the two fitted sheets on either side.
                bool exterior=false;
                for (std::size_t k=0;k<outsideRear[i].size();++k)
                    exterior|=outsideRear[i][k] && !frontProbe[i*4+k];
                if (!closesInDepth[i] && !exterior) continue;
                const auto p=rim[i];
                section.append(p);
                for (std::size_t axis=0;axis<2;++axis) {
                    region[axis]=std::min(region[axis],p[axis]-.5*cell);
                    region[axis+2]=std::max(region[axis+2],p[axis]+.5*cell);
                }
            }
            if (section.size()<2) continue;
            Json pair=Object{};
            assignNative(pair,"kind","garment_attachment");
            assignNative(pair,"source",indexNative(rear.carrier->target,"part"));
            assignNative(pair,"target",indexNative(front.carrier->target,"part"));
            assignNative(pair,"matching",true);
            assignNative(pair,"seam_region",array({region[0],region[1],region[2],region[3]}));
            assignNative(pair,"layer_join",true);
            assignNative(pair,"rim_points",ngRigPointsJson(section));
            assignNative(pair,"rim_radius",.5*cell);
            joins.emplace_back(section.size(),std::move(pair));
        }
        std::ranges::stable_sort(joins,std::greater{},[](const auto& join) { return join.first; });
        for (const auto& [hits,pair] : joins) pairs.append(pair);
    }
}

double rawDepth(const Matrix& localToRig, double scale, double gain, double offset,
        nicxlive::core::math::Vec2 p, double z) {
    const auto base = ngTransformHomogeneousPoint(localToRig,{p.x,p.y,0.f});
    const auto unit = ngTransformHomogeneousPoint(localToRig,{p.x,p.y,1.f}).z-base.z;
    return ((z-base.z)/(unit*scale)-offset)/gain;
}

// Preserve the ray hits against the fitted surface. Only cells outside that
// surface are filled, with a continuous extension of the observed boundary.
std::vector<double> extendFittedDepth(std::span<const XY> points,std::span<const double> z,std::size_t nx) {
    std::vector<std::size_t> known,unknown;
    for (std::size_t i=0;i<z.size();++i)
        (std::isfinite(z[i]) ? known : unknown).push_back(i);
    if (known.empty()) return {};
    std::vector<double> result(z.begin(),z.end());
    const auto squareDistance=[&](std::size_t a,std::size_t b) {
        const auto delta=add(points[a],points[b],-1.);
        return dot(delta,delta);
    };
    for (const auto i : unknown) {
        const auto nearest=std::ranges::min_element(known,{},[&](std::size_t j) { return squareDistance(i,j); });
        result[i]=result[*nearest];
    }
    struct Stencil {
        std::array<std::size_t,4> neighbors;
        std::array<double,4> weights{};
        double diagonal{}, boundary{};
    };
    std::vector<Stencil> stencils(z.size());
    for (const auto i : unknown) {
        auto& row=stencils[i];
        row.neighbors={i%nx ? i-1 : i, (i+1)%nx ? i+1 : i,
            i>=nx ? i-nx : i, i+nx<z.size() ? i+nx : i};
        for (std::size_t k=0;k<row.neighbors.size();++k) {
            const auto j=row.neighbors[k];
            if (i==j || j>=z.size()) continue;
            const auto weight=1./std::max(1.e-8,squareDistance(i,j));
            row.diagonal+=weight;
            if (std::isfinite(z[j])) row.boundary+=weight*z[j];
            else row.weights[k]=weight;
        }
    }
    const auto multiply=[&](std::span<const double> input,std::span<double> output) {
        for (const auto i : unknown) {
            const auto& row=stencils[i];
            auto value=row.diagonal*input[i];
            for (std::size_t k=0;k<row.neighbors.size();++k)
                if (row.weights[k]!=0.) value-=row.weights[k]*input[row.neighbors[k]];
            output[i]=value;
        }
    };
    // Solve the weighted harmonic extension with the measured depths as
    // fixed values. Convergence is measured in depth units at every hole.
    std::vector<double> residual(z.size()),direction(z.size()),gradient(z.size());
    multiply(result,gradient);
    for (const auto i : unknown) residual[i]=stencils[i].boundary-gradient[i];
    const auto [minHit,maxHit]=std::ranges::minmax_element(known,{},[&](auto i) { return z[i]; });
    const auto tolerance=1.e-6*std::max(1.,z[*maxHit]-z[*minHit]);
    double previousEnergy=0.;
    for (std::size_t pass=0;pass<unknown.size();++pass) {
        double error=0.,energy=0.;
        for (const auto i : unknown) {
            const auto correction=residual[i]/stencils[i].diagonal;
            error=std::max(error,std::abs(correction));
            energy+=residual[i]*correction;
        }
        if (error<=tolerance) break;
        const auto carry=previousEnergy>0. ? energy/previousEnergy : 0.;
        for (const auto i : unknown)
            direction[i]=residual[i]/stencils[i].diagonal+carry*direction[i];
        multiply(direction,gradient);
        double stiffness=0.;
        for (const auto i : unknown) stiffness+=direction[i]*gradient[i];
        if (!(stiffness>0.)) break;
        const auto step=energy/stiffness;
        for (const auto i : unknown) {
            result[i]+=step*direction[i];
            residual[i]-=step*gradient[i];
        }
        previousEnergy=energy;
    }
    return result;
}

Json registerFittedBodyJoints(const Json& program,const RigTargets& targets,const fit3d::FittedBody& fit,Matrix worldToRig,
        const std::shared_ptr<RigRoot>& root) {
    using Vec3=nicxlive::core::math::Vec3;
    using Bone=std::shared_ptr<ext::nodes::ExDepthBone>;
    struct Joint {
        Vec3 position;
        Vec3 head,tail;
    };
    const auto definitions = indexNative(indexNative(program,"scaffold"),"bones").sourceArrayValue();
    const auto neck = rigBone(root,targets,"rig/bone/head_root");
    const auto look = rigBone(root,targets,"rig/bone/head_top");
    std::map<Bone,Joint> joints;
    for (const auto& definition : definitions) {
        const auto key = nativeString(indexNative(definition,"id"));
        const auto bone = rigBone(root,targets,{},key.view());
        auto original=bone->localTransform.translation;
        for (auto node=bone;!node->lockToRoot;) {
            node=std::dynamic_pointer_cast<ext::nodes::ExDepthBone>(node->parentPtr());
            if (!node) break;
            original=original+node->localTransform.translation;
        }
        auto position=original;
        auto head=bone->restHead;
        const auto tip=definition.sourceObjectRef().if_contains("tip_landmark");
        const auto fitKey=tip ? anatomicalSpec(nativeString(*tip).view()).templateKey : key.view();
        const auto found=fit.bodyJoints.find(fitKey);
        if (found!=fit.bodyJoints.end()) {
            const auto& p=found->second;
            position=ngTransformHomogeneousPoint(worldToRig,{float(p[0]),float(p[1]),float(p[2])});
            head=position;
        }
        joints.emplace(bone,Joint{position,head,bone->restTail+(head-bone->restHead)});
    }
    // The depth of the head surface contact is independent of the joint axis.
    // Seat the two pivots at one depth before computing parent-local transforms.
    auto& skull = joints.at(look);
    skull.position.z = joints.at(neck).position.z;
    skull.tail.z += skull.position.z - skull.head.z;
    skull.head.z = skull.position.z;
    Json evidence=Object{};
    for (const auto& definition : definitions) {
        const auto key = nativeString(indexNative(definition,"id"));
        const auto bone = rigBone(root,targets,{},key.view());
        const auto& joint=joints.at(bone);
        auto parent=std::dynamic_pointer_cast<ext::nodes::ExDepthBone>(bone->parentPtr());
        auto local=joint.position;
        if (parent && !bone->lockToRoot) local=local-joints.at(parent).position;
        bone->localTransform.translation=local;
        bone->localTransform.update();
        bone->restHead=joint.head;
        bone->restTail=joint.tail;
        bone->transformChanged();
        const auto coords=[](Vec3 p) {return array({p.x,p.y,p.z});};
        Json record=Object{};
        assignNative(record,"position",coords(joint.position));
        assignNative(record,"local",coords(local));
        assignNative(record,"head",coords(joint.head));
        assignNative(record,"tail",coords(joint.tail));
        assignNative(evidence,key,record);
    }
    return evidence;
}

std::vector<XY> projectContourSamples(commands::depth::bone::DepthBoneGpuOffsetPacket& packet,
        std::span<const XYZ> samples,Matrix gridToRig,float gain,float offset,Task task) {
    namespace gpu=commands::depth::bone_gpu_async;
    using Vec2=nicxlive::core::math::Vec2;
    std::vector<XY> result;
    result.reserve(samples.size());
    constexpr auto limit=gpu::NgDepthBoneGpuAsyncMaxVertices;
    for (std::size_t start=0;start<samples.size();start+=limit) {
        const auto batch=samples.subspan(start,std::min<std::size_t>(limit,samples.size()-start));
        std::vector<Vec2> vertices;
        compat::Slice<float> depths;
        for (const auto& p : batch) {
            const auto local=ngTransformHomogeneousPoint(packet.rootToTarget,
                {float(p[0]),float(p[1]),float(p[2])});
            vertices.emplace_back(local.x,local.y);
            depths.append((local.z-offset)/gain);
        }
        auto dispatch=packet.dispatchPacket(nicxlive::core::math::Vec2Array(vertices),depths);
        std::uint32_t job{};
        compat::RetainedStringSlice error;
        enforceNativeLazy(gpu::ngSubmitDepthBoneGpuAsync(dispatch,job,error),
            [&] { return nativeText({error.view()}); },__LINE__);
        gpu::NgDepthBoneGpuAsyncResult projected;
        try {
            while (!projected.ready) {
                ngRigCheckpoint(task);
                enforceNativeLazy(gpu::ngPollDepthBoneGpuAsync(job,projected,error),
                    [&] { return nativeText({error.view()}); },__LINE__);
                if (!projected.ready) std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
        } catch (...) {
            gpu::ngCancelDepthBoneGpuAsync(job);
            throw;
        }
        for (std::size_t i=0;i<batch.size();++i)
            result.push_back(toPlane(gridToRig,{vertices[i].x+projected.xs[i],vertices[i].y+projected.ys[i]}));
    }
    return result;
}

contracts::Point2 inheritedContourPoint(contracts::Point2 query,std::span<const XY> rest,
        std::span<const XY> posed,std::span<const std::array<std::size_t,3>> faces) {
    const XY p{query[0],query[1]};
    auto best=std::numeric_limits<double>::infinity();
    auto result=p;
    for (const auto& face : faces) {
        const auto [a,b,c]=face;
        const auto weights=geometry::ngRigClosestTriangleWeights(query,
            {rest[a][0],rest[a][1]},{rest[b][0],rest[b][1]},{rest[c][0],rest[c][1]});
        XY base{},target{};
        for (std::size_t k=0;k<3;++k) {
            base=add(base,rest[face[k]],weights[k]);
            target=add(target,posed[face[k]],weights[k]);
        }
        const auto d=distance(p,base);
        if (d>=best) continue;
        best=d;
        result=add(target,add(p,base,-1.));
        if (best<1.e-8) break;
    }
    return {result[0],result[1]};
}

void limitOutlineFolds(std::span<const XY> rest,std::span<const std::array<std::size_t,3>> faces,
        const std::vector<bool>& fixed,std::vector<XY>& offsets) {
    const auto area=[](XY a,XY b,XY c) {
        const auto u=add(b,a,-1.),v=add(c,a,-1.);
        return u[0]*v[1]-u[1]*v[0];
    };
    const auto safeFace=[&](const auto& face,double gain) {
        const auto [a,b,c]=face;
        const auto base=area(rest[a],rest[b],rest[c]);
        if (base==0.) return true;
        return area(add(rest[a],offsets[a],gain),add(rest[b],offsets[b],gain),
            add(rest[c],offsets[c],gain))/base>=.5;
    };
    // Preserve the motion of the rest of the outline when a thin triangle
    // needs a smaller displacement gradient.
    for (unsigned pass=0;pass<16;++pass) {
        std::vector<XY> safe(offsets.size());
        std::vector<unsigned> counts(offsets.size());
        bool limited=false;
        for (const auto& face : faces) {
            const auto [a,b,c]=face;
            if (safeFace(face,1.)) continue;
            limited=true;
            auto mean=add(add(offsets[a],offsets[b]),offsets[c]);
            for (auto& v : mean) v/=3.;
            if (fixed[a] || fixed[b] || fixed[c]) mean={};
            for (const auto i : face) if (!fixed[i]) {
                safe[i]=add(safe[i],mean);
                ++counts[i];
            }
        }
        if (!limited) return;
        for (std::size_t i=0;i<offsets.size();++i) if (counts[i])
            offsets[i]=add(add({},offsets[i],.5),safe[i],.5/counts[i]);
    }
    // The remaining offsets share one gain, including beside welded points.
    // Resetting only vertices from an unsafe triangle leaves a visible kink.
    const auto safeGain=[&](double gain) {
        return std::ranges::all_of(faces,[&](const auto& face) { return safeFace(face,gain); });
    };
    if (safeGain(1.)) return;
    double low=0.,high=1.;
    while (high-low>1.e-6) {
        const auto mid=std::midpoint(low,high);
        if (safeGain(mid)) low=mid;
        else high=mid;
    }
    for (auto& offset : offsets) offset=add({},offset,low);
}

struct GridCorner {
    std::size_t origin, horizontal, vertical;
    double inverseWidth, inverseHeight;
};

void repairProjectedPart(std::span<const XY> neutral,std::span<const std::array<std::size_t,3>> faces,
        const std::vector<bool>& pinned,std::vector<XY>& posed,unsigned maxPasses=96) {
    struct Face {
        std::array<std::size_t,3> vertices;
        double minimum;
    };
    const auto area=[](XY a,XY b,XY c) {
        const auto u=add(b,a,-1.),v=add(c,a,-1.);
        return u[0]*v[1]-u[1]*v[0];
    };
    std::vector<Face> constraints;
    for (auto face : faces) {
        const auto [a,b,c]=face;
        const auto rest=area(neutral[a],neutral[b],neutral[c]);
        if (std::abs(rest)<=1.e-6 || (pinned[a] && pinned[b] && pinned[c])) continue;
        if (rest<0.) std::swap(face[1],face[2]);
        constraints.push_back({face,.1*std::abs(rest)});
    }
    // The renderer joins the sampled vertices by straight segments. A
    // triangle that spans grid cells can fold even when each cell is valid.
    for (unsigned pass=0;pass<maxPasses;++pass) {
        bool changed=false;
        for (const auto& face : constraints) {
            const auto [i,j,k]=face.vertices;
            const auto a=posed[i],b=posed[j],c=posed[k];
            const auto deficit=face.minimum-area(a,b,c);
            if (deficit<=face.minimum*1.e-3) continue;
            const XY first{b[1]-c[1],c[0]-b[0]},second{c[1]-a[1],a[0]-c[0]},third{a[1]-b[1],b[0]-a[0]};
            const std::array<XY,3> gradient{pinned[i] ? XY{} : first,pinned[j] ? XY{} : second,
                pinned[k] ? XY{} : third};
            const auto weight=dot(gradient[0],gradient[0])+dot(gradient[1],gradient[1])+dot(gradient[2],gradient[2]);
            if (weight<=1.e-12) continue;
            for (std::size_t v=0;v<gradient.size();++v)
                posed[face.vertices[v]]=add(posed[face.vertices[v]],gradient[v],deficit/weight);
            changed=true;
        }
        if (!changed) return;
    }
}

using SharedWeldFaces=std::map<std::uint32_t,std::vector<std::array<std::size_t,3>>>;

struct ShoulderTransitions {
    using Link=nicxlive::core::nodes::WeldingLink;
    std::map<std::uint32_t,shell::WeldTransitions> patches;
    std::map<std::uint32_t,std::set<std::uint32_t>> drivers;
    using MotionKey=std::tuple<std::uint32_t,std::uint32_t,unsigned,unsigned>;
    std::map<MotionKey,std::vector<XY>> motions;

    // Independent clothing grids already contain the projected torso motion.
    // Pass through only the additional displacement from the Part weld.
    void capture(MotionKey key,std::span<const XY> before,std::span<const XY> after) {
        auto& motion=motions[key];
        motion.reserve(before.size());
        for (std::size_t i=0;i<before.size();++i) motion.push_back(add(after[i],before[i],-1.));
    }

    // Read the actual inherited surface at the joined vertices, including
    // parent transforms. Restore both sides even when sampling is interrupted.
    template<class Puppet,class Sample>
    void sampleFree(const Puppet& puppet,Sample&& sample) const {
        if (drivers.empty()) return;
        std::vector<std::pair<Link*,decltype(Link::indices)>> saved;
        const auto save=[&](auto id,auto peer) {
            const auto part=std::dynamic_pointer_cast<nicxlive::core::nodes::Part>(puppet->findNodeById(id));
            if (part) for (auto& link : part->weldedLinks)
                if (link.targetUUID==peer) saved.emplace_back(&link,link.indices);
        };
        for (const auto& [id,peers] : drivers) for (const auto peer : peers) {
            save(id,peer);
            save(peer,id);
        }
        compat::ngRunWithScopeExit([&] {
            for (auto& entry : saved) entry.first->indices={};
            puppet->update();
            sample();
        },[&] { for (auto& [link,indices] : saved) link->indices=indices; });
    }
};

// A follower can triangulate the same welded vertices differently. Both sets
// of faces constrain the one surface that owns their positions.
void appendWeldFaces(SharedWeldFaces& shared, std::uint32_t driver,
        nicxlive::core::nodes::Part& follower, const nicxlive::core::nodes::WeldingLink& link) {
    auto& faces=shared[driver];
    const auto& indices=follower.getMesh().indices;
    for (std::size_t i=0;i+2<indices.size();i+=3) {
        if (indices[i]>=link.indices.size() || indices[i+1]>=link.indices.size() ||
            indices[i+2]>=link.indices.size()) continue;
        const auto a=link.indices[indices[i]],b=link.indices[indices[i+1]],c=link.indices[indices[i+2]];
        if (a>=0 && b>=0 && c>=0) faces.push_back({std::size_t(a),std::size_t(b),std::size_t(c)});
    }
}

void recordPartOperation(Array& log,std::uint32_t part,const char* rule,std::uint32_t parameter) {
    Json item=Object{};
    assignNative(item,"part",part);
    assignNative(item,"rule",core::settings::SettingsString(nativeText({rule})));
    assignNative(item,"parameter",parameter);
    log.append(item);
}

void repairWeldedBodyRoll(const Json& state,Task task,Array& log,const std::set<std::uint32_t>* contactParts=nullptr,
        const SharedWeldFaces* sharedFaces=nullptr,ShoulderTransitions* shoulders=nullptr) {
    std::set<std::uint32_t> parts;
    if (contactParts) parts=*contactParts;
    else {
        for (const auto& pair : get(state,"surface_pairs",Array{}).sourceArrayValue())
            if (stringGet(pair,"kind","")=="hip_attachment" &&
                stringGet(pair,"status","")=="applied_readback_verified")
                parts.insert(uuid(indexNative(pair,"source")));
        for (const auto& part : get(state,"torso_supported_parts",Array{}).sourceArrayValue())
            parts.insert(uuid(part));
    }
    if (parts.empty()) return;
    task->runOnMainThread([&] {
        using Part=nicxlive::core::nodes::Part;
        using Binding=nicxlive::core::param::DeformationParameterBinding;
        const auto puppet=project::incActivePuppet();
        const auto roll=rigParameter(state,puppet,"Body::Roll");
        const auto yawPitch=rigParameter(state,puppet,"Body::Yaw-Pitch");
        if (!roll || !yawPitch) return;
        const auto rollNeutral=roll->findClosestKeypoint(roll->defaults);
        struct Patch {
            std::shared_ptr<Part> part;
            std::shared_ptr<Binding> authored;
            std::vector<bool> pinned;
            std::vector<XY> neutral;
            std::vector<std::array<std::size_t,3>> faces;
            std::vector<compat::Slice<float>> keys;
        };
        struct Pose {
            Matrix frame,inverseFrame;
            std::vector<XY> vertices;
        };
        const auto readPose=[](const std::shared_ptr<Part>& part) {
            const auto matrix=part->meshOverlayMatrix();
            Pose pose{matrix,inverse(matrix),{}};
            const auto vertices=part->meshOverlayPoints();
            pose.vertices.reserve(vertices.size());
            for (std::size_t i=0;i<vertices.size();++i) {
                const auto p=vertices.at(i);
                pose.vertices.push_back(toPlane(matrix,{p.x,p.y}));
            }
            return pose;
        };
        yawPitch->value=yawPitch->defaults;
        roll->value=roll->defaults;
        puppet->update();
        std::vector<Patch> patches;
        for (const auto id : parts) {
            if (!task->acceptsTarget(id)) continue;
            const auto part=std::dynamic_pointer_cast<Part>(puppet->findNodeById(id));
            if (!part) continue;
            const auto authored=std::dynamic_pointer_cast<Binding>(roll->getBinding(part,"deform"));
            if (authored && !contactParts) continue;
            bool dynamic=false;
            for (auto node=part->parentPtr();node;node=node->parentPtr())
                if (const auto grid=std::dynamic_pointer_cast<Grid>(node)) dynamic|=grid->dynamic;
            if (dynamic) continue;
            auto& patch=patches.emplace_back(Patch{part,authored,{},readPose(part).vertices,{}, {}});
            patch.keys.resize(roll->axisPoints[0].size());
            patch.pinned.resize(patch.neutral.size());
            for (const auto& link : part->weldedLinks) {
                if (sharedFaces && sharedFaces->contains(id) && link.weight==1.f) continue;
                for (std::size_t i=0;i<patch.pinned.size() && i<link.indices.size();++i)
                    if (link.indices[i]>=0) patch.pinned[i]=true;
            }
            // Contact keys follow the welded torso without adding a second
            // Welding driver. Preserve those anchors when repairing mixed poses.
            if (contactParts) for (const auto& outline : get(state,"fitted_body_outlines",Array{}).sourceArrayValue()) {
                if (uuid(indexNative(outline,"part"))!=id) continue;
                const auto* pairs=outline.sourceObjectRef().if_contains("neck_contact_pairs");
                if (!pairs) continue;
                const auto ids=ngRigNumbers(*pairs);
                for (std::size_t i=0;i+1<ids.size();i+=2)
                    patch.pinned.at(std::size_t(ids[i]))=true;
            }
            const auto& indices=part->getMesh().indices;
            for (std::size_t i=0;i+2<indices.size();i+=3)
                patch.faces.push_back({indices[i],indices[i+1],indices[i+2]});
            if (sharedFaces && sharedFaces->contains(id)) {
                const auto& faces=sharedFaces->at(id);
                patch.faces.insert(patch.faces.end(),faces.begin(),faces.end());
            }
        }
        if (patches.empty()) return;

        for (unsigned r=0;r<roll->axisPoints[0].size();++r) {
            if (r==rollNeutral.x) continue;
            ngRigCheckpoint(task);
            roll->value=roll->unmapValue({roll->axisPoints[0][r],roll->axisPoints[1][0]});
            std::map<std::uint32_t,Pose> free;
            if (shoulders) {
                yawPitch->value=yawPitch->defaults;
                shoulders->sampleFree(puppet,[&] {
                    for (const auto& patch : patches) if (shoulders->patches.contains(patch.part->getUUID()))
                        free.emplace(patch.part->getUUID(),readPose(patch.part));
                });
            }
            std::vector<std::vector<Pose>> samples(patches.size());
            for (const auto yaw : yawPitch->axisPoints[0]) for (const auto pitch : yawPitch->axisPoints[1]) {
                yawPitch->value=yawPitch->unmapValue({yaw,pitch});
                puppet->update();
                for (std::size_t i=0;i<patches.size();++i) samples[i].push_back(readPose(patches[i].part));
            }
            for (std::size_t i=0;i<patches.size();++i) {
                auto& patch=patches[i];
                std::vector<XY> local(patch.neutral.size());
                const auto id=patch.part->getUUID();
                if (const auto found=free.find(id);found!=free.end()) {
                    const auto center=yawPitch->findClosestKeypoint(yawPitch->defaults);
                    const auto& pose=samples[i][center.x*yawPitch->axisPoints[1].size()+center.y];
                    auto adjusted=pose.vertices;
                    if (shoulders->patches.at(id).apply(found->second.vertices,adjusted)) {
                        shoulders->capture({id,roll->getUUID(),r,0},found->second.vertices,adjusted);
                        for (std::size_t v=0;v<local.size();++v) if (!patch.pinned[v])
                            local[v]=add(toPlane(pose.inverseFrame,adjusted[v]),toPlane(pose.inverseFrame,pose.vertices[v]),-1.);
                    }
                }
                // A single roll key has to work with every authored yaw/pitch
                // key. Project it against the drawn triangles in those poses.
                // Thin faces along a fold can have opposing area gradients
                // at opposite yaw angles. Allow the shared roll key to settle.
                for (unsigned pass=0;pass<96;++pass) {
                    double largest=0.;
                    for (const auto& pose : samples[i]) {
                        const auto origin=toPlane(pose.frame,{});
                        const auto localOrigin=toPlane(pose.inverseFrame,{});
                        auto posed=pose.vertices;
                        for (std::size_t v=0;v<posed.size();++v)
                            posed[v]=add(posed[v],add(toPlane(pose.frame,local[v]),origin,-1.));
                        const auto before=posed;
                        repairProjectedPart(patch.neutral,patch.faces,patch.pinned,posed);
                        for (std::size_t v=0;v<posed.size();++v) {
                            if (patch.pinned[v]) continue;
                            const auto correction=add(posed[v],before[v],-1.);
                            largest=std::max(largest,dot(correction,correction));
                            local[v]=add(local[v],add(toPlane(pose.inverseFrame,correction),localOrigin,-1.));
                        }
                    }
                    if (largest<1.e-6) break;
                }
                if (std::ranges::none_of(local,[](XY p) { return dot(p,p)>1.e-6; })) continue;
                auto& offsets=patch.keys[r];
                const auto prior=patch.authored ? patch.authored->getValue({r,0}).vertexOffsets :
                    nicxlive::core::math::Vec2Array{};
                for (std::size_t i=0;i<local.size();++i) {
                    const auto base=i<prior.size() ? prior.at(i) : nicxlive::core::math::Vec2{};
                    offsets.append(float(local[i][0]+base.x));
                    offsets.append(float(local[i][1]+base.y));
                }
            }
        }
        for (const auto& patch : patches) {
            if (std::ranges::all_of(patch.keys,[](const auto& key) { return key.empty(); })) continue;
            const auto context=editorContext({patch.part});
            context->parameters({roll});
            context->hasExplicitKeyPoint(true);
            const compat::Slice<float> zero(std::vector<float>(patch.neutral.size()*2));
            for (unsigned r=0;r<patch.keys.size();++r) {
                if (patch.keys[r].empty() && patch.authored && patch.authored->isSet({r,0})) continue;
                const auto& offsets=patch.keys[r].empty() ? zero : patch.keys[r];
                context->keyPoint({r,0});
                const auto result=commandSource([&] {
                    return createNativeObject<commands::model::set_deform_binding::SetDeformBindingCommand>(
                        compat::RetainedString::fromStaticLiteral("deform"),offsets,true,false);
                },[&] { return context; });
                enforceNativeLazy(result->succeeded,[&] { return result->message; },__LINE__);
            }
            recordPartOperation(log,patch.part->getUUID(),"weld_roll",roll->getUUID());
        }
        yawPitch->value=yawPitch->defaults;
        roll->value=roll->defaults;
        puppet->update();
    });
}

struct GridGradient {
    XY horizontal, vertical;

    double minimumStretch() const {
        return .5*(horizontal[0]+vertical[1]-std::hypot(
            horizontal[0]-vertical[1],horizontal[1]+vertical[0]));
    }
};

GridGradient gridGradient(const GridCorner& cell,std::span<const XY> points) {
    return {
        add({},add(points[cell.horizontal],points[cell.origin],-1.),cell.inverseWidth),
        add({},add(points[cell.vertical],points[cell.origin],-1.),cell.inverseHeight)
    };
}

void smoothFittedGrid(std::span<const XY> rest,std::size_t columns,std::vector<XY>& offsets) {
    auto filtered=offsets;
    for (unsigned pass=0;pass<4;++pass) for (std::size_t axis=0;axis<2;++axis) {
        const auto stride=axis==0 ? 1 : columns;
        const auto count=axis==0 ? columns : rest.size()/columns;
        for (std::size_t i=0;i<rest.size();++i) {
            const auto index=(i/stride)%count;
            if (index==0 || index+1==count) {
                filtered[i]=offsets[i];
                continue;
            }
            const auto before=i-stride,after=i+stride;
            const auto t=(rest[i][axis]-rest[before][axis])/(rest[after][axis]-rest[before][axis]);
            // Eliminate grid-scale ripples while reproducing affine motion,
            // including on grids whose axes have unequal spacing.
            const auto tangent=add(add({},offsets[before],1.-t),offsets[after],t);
            filtered[i]=add(add({},offsets[i],.5),tangent,.5);
        }
        offsets.swap(filtered);
    }
}

constexpr double minimumGridStretch=.12;

struct BoneSegment {
    XY start,end;
    double jointRadius;

    double station(XY point) const {
        const auto span=add(end,start,-1.);
        return dot(add(point,start,-1.),span)/std::sqrt(dot(span,span));
    }

    XY transport(XY point,XY posedStart,XY posedEnd) const {
        const auto restSpan=add(end,start,-1.),posedSpan=add(posedEnd,posedStart,-1.);
        const auto relative=add(point,start,-1.);
        const auto at=dot(relative,restSpan)/dot(restSpan,restSpan);
        const auto lateral=dot(relative,XY{-restSpan[1],restSpan[0]})/std::sqrt(dot(restSpan,restSpan));
        const auto across=add({},XY{-posedSpan[1],posedSpan[0]},1./std::sqrt(dot(posedSpan,posedSpan)));
        return add(add(posedStart,posedSpan,at),across,lateral);
    }
};

double jointFade(double t) {
    t=std::clamp(t,0.,1.);
    return t*t*(3.-2.*t);
}

// The clavicle spans the neck base and the upper-arm joint. The bust is
// anterior to the rib cage and must not displace either end of that span.
// Work in the rest skeleton's frame, including for a tilted or asymmetric PSD.
struct ClavicleFrame {
    XY base,down,across;
    double length{},front{};
    std::array<XYZ,2> shoulders;

    template<class Point>
    ClavicleFrame(const ext::JointFalloff& field,Point sternum,Point left,Point right)
        : base{field.x,field.y},down{field.dx,field.dy},across{field.dy,-field.dx},
          length(field.length),front(sternum.z),shoulders{{{right.x,right.y,right.z},{left.x,left.y,left.z}}} {
        if (dot(add(xy(shoulders[0]),base,-1.),across)>0.) std::swap(shoulders[0],shoulders[1]);
    }

    struct Sample { XYZ point; double weight, ribCage, shoulder; };

    Sample sample(XY p,double surface) const {
        const auto q=add(p,base,-1.);
        const double x=dot(q,across);
        const auto& shoulder=shoulders[x<0. ? 0 : 1];
        const auto end=add(xy(shoulder),base,-1.);
        const double half=std::abs(dot(end,across));
        if (length<=1.e-5 || half<=1.e-5) return {};
        const double side=jointFade(std::abs(x)/half);
        const double station=dot(q,down);
        const double line=std::clamp(dot(end,down),0.,length)*side;
        // Retain the full shoulder motion along the seam. Fade into the
        // fitted front below it, over the remaining distance to the chest.
        const double reach=std::max(length-line,half*.5);
        const double weight=1.-jointFade((station-line)/reach);
        const double ribCage=1.-jointFade((station-length)/half);
        // Keep the actual front of the throat and rib cage between the
        // joints. A clavicle is an internal support, not a garment surface.
        const double z=std::isfinite(surface) ? surface : front;
        return {{p[0],p[1],std::lerp(z,shoulder[2],side)},weight,ribCage,side};
    }
};

struct StretchElement {
    std::array<std::size_t,3> indices;
    XY u,v; // Rows of the inverse rest edge matrix.
};

// A seam and an independently projected joint can pull adjacent rows apart.
// Distribute the excess along the most stretched direction without moving
// anchors. Preserve rigid motion and enforce fold safety afterwards.
void relaxSurfaceStretch(std::span<const StretchElement> cells,const std::vector<bool>& pinned,
        std::vector<XY>& offsets) {
    constexpr double limit=1.15; // Allow foreshortening recovery and moderate cloth stretch.
    for (unsigned pass=0;pass<48;++pass) {
        bool changed=false;
        for (const auto& cell : cells) {
            const auto [a,b,d]=cell.indices;
            const auto first=add(offsets[b],offsets[a],-1.);
            const auto second=add(offsets[d],offsets[a],-1.);
            const GridGradient j{
                add(add({1.,0.},first,cell.u[0]),second,cell.v[0]),
                add(add({0.,1.},first,cell.u[1]),second,cell.v[1])};
            const auto xx=dot(j.horizontal,j.horizontal),yy=dot(j.vertical,j.vertical);
            const auto xy=dot(j.horizontal,j.vertical);
            // The largest singular value of the local map bounds all edge stretches.
            const auto squared=.5*(xx+yy+std::hypot(xx-yy,2.*xy));
            if (squared<=limit*limit+1.e-4) continue;
            const auto angle=.5*std::atan2(2.*xy,xx-yy);
            const auto c=std::cos(angle),s=std::sin(angle);
            const auto along=add(add({},j.horizontal,c),j.vertical,s);
            const auto u=dot({c,s},cell.u),v=dot({c,s},cell.v);
            const auto wa=pinned[a] ? 0. : -u-v,wb=pinned[b] ? 0. : u,wd=pinned[d] ? 0. : v;
            const auto weight=wa*wa+wb*wb+wd*wd;
            if (weight<=1.e-12) continue;
            // A nearly pinned direction must not send the last free point
            // arbitrarily far along an almost perpendicular edge.
            const auto step=(1.-limit/std::sqrt(squared))/std::max(weight,u*u+v*v);
            offsets[a]=add(offsets[a],along,-step*wa);
            offsets[b]=add(offsets[b],along,-step*wb);
            offsets[d]=add(offsets[d],along,-step*wd);
            changed=true;
        }
        if (!changed) break;
    }
}

void repairGridFolds(std::span<const std::vector<XY>> bases,std::span<const GridCorner> cells,
        std::span<const XY> rest,std::vector<XY>& offsets,std::span<const double> ribSupport={}) {
    constexpr double tolerance=1.e-4;
    std::vector<std::vector<GridGradient>> gradients;
    for (const auto& base : bases) {
        auto& row=gradients.emplace_back();
        row.reserve(cells.size());
        for (const auto& cell : cells) row.push_back(gridGradient(cell,base));
    }
    const auto combined=[&](std::size_t base,std::size_t i,std::span<const XY> values) {
        const auto d=gridGradient(cells[i],values);
        const auto& b=gradients[base][i];
        return GridGradient{add(b.horizontal,d.horizontal),add(b.vertical,d.vertical)};
    };
    const auto projected=offsets;
    // Jacobians with positive symmetric parts form a convex set. This protects the
    // interpolated yaw/pitch and roll poses as well as the authored keys.
    for (unsigned pass=0;pass<96;++pass) {
        bool violated=false;
        for (std::size_t base=0;base<bases.size();++base) for (std::size_t i=0;i<cells.size();++i) {
            const auto j=combined(base,i,offsets);
            // Preserve the projected rib cage before checking combined roll
            // poses. The latter still need the hard non-folding constraint.
            const auto minimum=base==0 && !ribSupport.empty() ? ribSupport[cells[i].origin] : minimumGridStretch;
            const auto deficit=minimum-j.minimumStretch();
            if (deficit<=tolerance) continue;
            violated=true;
            const auto& cell=cells[i];
            const auto angle=.5*std::atan2(j.horizontal[1]+j.vertical[0],j.horizontal[0]-j.vertical[1]);
            const XY direction{-std::sin(angle),std::cos(angle)};
            const auto h=direction[0]*cell.inverseWidth,v=direction[1]*cell.inverseHeight;
            const auto step=deficit/(h*h+v*v+(h+v)*(h+v));
            offsets[cell.origin]=add(offsets[cell.origin],direction,-step*(h+v));
            offsets[cell.horizontal]=add(offsets[cell.horizontal],direction,step*h);
            offsets[cell.vertical]=add(offsets[cell.vertical],direction,step*v);
        }
        if (!violated) return;
    }
    // Use the projected affine motion if an extreme local compression still
    // needs limiting. Keep translation and the overall direction of motion.
    XY center{},translation{};
    for (std::size_t i=0;i<rest.size();++i) {
        center=add(center,rest[i],1./rest.size());
        translation=add(translation,projected[i],1./rest.size());
    }
    XY horizontal{},vertical{};
    double xx=0.,yy=0.;
    for (std::size_t i=0;i<rest.size();++i) {
        const auto p=add(rest[i],center,-1.);
        const auto delta=add(projected[i],translation,-1.);
        horizontal=add(horizontal,delta,p[0]);
        vertical=add(vertical,delta,p[1]);
        xx+=p[0]*p[0];
        yy+=p[1]*p[1];
    }
    horizontal=add({},horizontal,1./xx);
    vertical=add({},vertical,1./yy);
    // Each roll base already satisfies the lower bound. Project only unsafe
    // compressive components of the affine displacement onto the available
    // stretch budget. Isotropic expansion also lengthens unrelated directions.
    double budget=INFINITY;
    for (const auto& row : gradients) for (const auto& b : row)
        budget=std::min(budget,b.minimumStretch()-minimumGridStretch);
    const auto angle=.5*std::atan2(horizontal[1]+vertical[0],horizontal[0]-vertical[1]);
    const double c=std::cos(angle),s=std::sin(angle);
    for (const XY axis : {XY{c,s},XY{-s,c}}) {
        const auto along=add(add({},horizontal,axis[0]),vertical,axis[1]);
        const auto deficit=std::max(0.,-budget-dot(axis,along));
        horizontal=add(horizontal,axis,deficit*axis[0]);
        vertical=add(vertical,axis,deficit*axis[1]);
    }
    std::vector<std::pair<GridGradient,GridGradient>> blends;
    for (std::size_t base=0;base<bases.size();++base) for (std::size_t i=0;i<cells.size();++i) {
        const auto deformed=combined(base,i,offsets);
        if (deformed.minimumStretch()<minimumGridStretch-tolerance) {
            const auto& b=gradients[base][i];
            blends.push_back({{add(b.horizontal,horizontal),add(b.vertical,vertical)},deformed});
        }
    }
    if (blends.empty()) return;
    double low=0.,high=1.;
    while (high-low>1.e-6) {
        const auto gain=std::midpoint(low,high);
        const auto safe=std::ranges::all_of(blends,[&](const auto& pair) {
            const auto& [affine,deformed]=pair;
            const GridGradient blended{
                add(affine.horizontal,add(deformed.horizontal,affine.horizontal,-1.),gain),
                add(affine.vertical,add(deformed.vertical,affine.vertical,-1.),gain)};
            return blended.minimumStretch()>=minimumGridStretch-tolerance;
        });
        if (safe) low=gain;
        else high=gain;
    }
    for (std::size_t i=0;i<rest.size();++i) {
        const auto p=add(rest[i],center,-1.);
        const auto affine=add(add(translation,horizontal,p[0]),vertical,p[1]);
        offsets[i]=add(affine,add(offsets[i],affine,-1.),low);
    }
}

}

void stabilizeHeadPitchProjection(const std::shared_ptr<nicxlive::core::param::Parameter>& body,
        const std::vector<std::shared_ptr<nicxlive::core::nodes::Node>>& surfaces) {
    using Part = nicxlive::core::nodes::Part;
    using Field = nicxlive::core::param::DeformationParameterBinding;
    if (surfaces.empty()) return;
    const auto puppet = surfaces.front()->puppetRef();
    const auto saved = body->value;
    body->value = body->defaults;
    puppet->update();
    struct Patch {
        std::shared_ptr<Part> part;
        std::shared_ptr<Field> field;
        std::vector<XY> neutral;
        std::vector<std::array<std::size_t,3>> faces;
        std::vector<bool> pinned;
    };
    const auto read = [](const std::shared_ptr<Part>& part) {
        std::vector<XY> result;
        for (const auto p : part->meshOverlayPoints()) result.push_back({p.x,p.y});
        return result;
    };
    std::vector<Patch> patches;
    for (const auto& surface : surfaces) {
        const auto part = std::dynamic_pointer_cast<Part>(surface);
        if (!part) continue;
        const auto field = std::dynamic_pointer_cast<Field>(body->getBinding(part,"deform"));
        if (!field) continue;
        auto& patch = patches.emplace_back(Patch{part,field,read(part),{},{}});
        patch.pinned.resize(patch.neutral.size());
        for (const auto& link : part->weldedLinks)
            for (std::size_t i=0; i<std::min(patch.pinned.size(),link.indices.size()); ++i)
                if (link.indices[i]>=0) patch.pinned[i] = true;
        const auto& indices = part->getMesh().indices;
        for (std::size_t i=0; i+2<indices.size(); i+=3)
            patch.faces.push_back({indices[i],indices[i+1],indices[i+2]});
    }
    // A fitted contour can fold a thin triangle after the grid is applied.
    // Constrain the rendered shape, keeping the joint and the face controls intact.
    const auto center = body->findClosestKeypoint(body->defaults);
    const auto& pitch = body->axisPoints[1];
    const auto project = [&](unsigned x, unsigned y, unsigned inner, float weight) {
        const float yAxis = std::lerp(pitch[inner],pitch[y],weight);
        body->value = body->unmapValue({body->axisPoints[0][x],yAxis});
        puppet->update();
        bool changed = false;
        for (const auto& patch : patches) {
            const auto actual = read(patch.part);
            if (actual.size()!=patch.neutral.size()) throw std::runtime_error("Head mesh changed during pitch bake");
            auto target = actual;
            repairProjectedPart(patch.neutral,patch.faces,patch.pinned,target);
            if (target==actual) continue;
            auto value = patch.field->getValue({x,y});
            if (value.vertexOffsets.size()!=actual.size()) throw std::runtime_error("Head residual size mismatch");
            for (std::size_t i=0; i<actual.size(); ++i) {
                const auto delta = add(target[i],actual[i],-1.);
                if (dot(delta,delta)<1.e-8) continue;
                const auto p = value.vertexOffsets.at(i);
                value.vertexOffsets[i] = {p.x+float(delta[0])/weight,p.y+float(delta[1])/weight};
                changed = true;
            }
            patch.field->setValue({x,y},value);
        }
        return changed;
    };
    // Work outwards. The inner key is fixed, so a change at the midpoint
    // requires twice that displacement at the outer key.
    for (const int side : {-1,1}) {
        for (int index=int(center.y)+side; index>=0 && std::size_t(index)<pitch.size(); index+=side) {
            const auto y = unsigned(index), inner = unsigned(index-side);
            for (unsigned x=0; x<body->axisPoints[0].size(); ++x) {
                // Adjacent contour triangles can share the vertex displaced by
                // a midpoint projection. Always finish by checking the key.
                bool atKey = project(x,y,inner,1.f);
                for (unsigned pass=0; pass<12; ++pass) {
                    if (!project(x,y,inner,.5f) && !atKey) break;
                    atKey = project(x,y,inner,1.f);
                }
            }
        }
    }
    for (const auto& patch : patches) patch.field->reInterpolate();
    body->value = saved;
    puppet->update();
}

Json stabilizeFittedBodyGrids(Json state,Task task) {
    const auto fitted=get(state,"fitted_body_depth",Object{});
    const auto grids=get(fitted,"grids",Array{}).sourceArrayValue();
    if (grids.empty()) return state;
    Array repaired,torsoSupportedParts,gridOperations,upperContacts;
    task->runOnMainThread([&] {
        using Grid=nicxlive::core::nodes::GridDeformer;
        using Binding=nicxlive::core::param::DeformationParameterBinding;
        using Part=nicxlive::core::nodes::Part;
        const auto puppet=project::incActivePuppet();
        const auto yawPitch=rigParameter(state,puppet,"Body::Yaw-Pitch");
        const auto roll=rigParameter(state,puppet,"Body::Roll");
        struct SeamSample { contracts::Point2 donorPoint,receiverPoint; double distance,anchorDistance; };
        struct SeamBlend {
            std::shared_ptr<Grid> donor;
            Matrix receiverFromDonor;
            compat::Slice<double> xs,ys;
            double radius{};
            bool carriesSurface{};
            bool limbAttachment{};
            std::vector<SeamSample> samples;
        };
        std::map<std::uint32_t,std::uint32_t> gridByPart;
        std::set<std::uint32_t> neckGrids,skinGrids,upperGrids,necklines,continuousPanels,backGrids;
        std::map<std::uint32_t,compat::Slice<double>> neckSupport;
        std::set<std::uint32_t> neckGarments;
        for (const auto& entry : get(state,"fitted_neck_support",Array{}).sourceArrayValue()) {
            const auto id=uuid(indexNative(entry,"grid"));
            neckSupport.emplace(id,ngRigNumbers(indexNative(entry,"front")));
            if (get(entry,"garment",false).as_bool()) neckGarments.insert(id);
        }
        for (const auto& t : get(state,"targets",Array{}).sourceArrayValue()) {
            const auto grid=uuid(indexNative(t,"grid"));
            gridByPart.emplace(uuid(indexNative(t,"part")),grid);
            if (stringGet(t,"owner","")!="torso") continue;
            const auto role=stringGet(t,"role",""),chart=stringGet(t,"chart","");
            if (role=="neck") neckGrids.insert(grid);
            if (role=="torso" && chart=="body") skinGrids.insert(grid);
            if (chart=="neckline") necklines.insert(grid);
            if (chart=="attachment:back") backGrids.insert(grid);
            if (chart=="body" || chart=="neckline" || chart=="topwear_front" ||
                    chart.starts_with("chest_volume")) upperGrids.insert(grid);
        }
        for (const auto& material : get(state,"materials",Array{}).sourceArrayValue()) {
            if (stringGet(material,"semantic_source","")!="continuous_garment_covers_torso") continue;
            const auto grid=gridByPart.find(uuid(indexNative(material,"uuid")));
            if (grid!=gridByPart.end() && upperGrids.contains(grid->second)) continuousPanels.insert(grid->second);
        }
        // A continuous torso painting can include the neck with no separate
        // neck layer. Its attachment must still meet the head socket.
        if (neckGrids.empty()) neckGrids=skinGrids;
        std::set<std::uint32_t> fittedGrids;
        std::vector<std::uint32_t> pending;
        for (const auto& entry : grids) {
            const auto id=uuid(entry);
            if (fittedGrids.insert(id).second) pending.push_back(id);
        }
        auto pairs=get(state,"shoulder_pairs",Array{}).sourceArrayValue().duplicate();
        const auto shoulderPairCount=pairs.size();
        for (const auto& pair : get(state,"surface_pairs",Array{}).sourceArrayValue()) pairs.append(pair);
        struct SegmentGuide {
            BoneSegment frame;
            std::map<std::tuple<std::uint32_t,unsigned,unsigned>,std::array<XY,2>> endpoints;
            std::shared_ptr<ext::nodes::ExDepthBone> parent;
        };
        using PoseKey=std::tuple<std::uint32_t,unsigned,unsigned>;
        struct LimbSupport {
            Matrix toWorld,fromWorld;
            compat::Slice<double> xs,ys;
            std::map<PoseKey,compat::Slice<contracts::Point2>> corrections;
        };
        struct TorsoSupport {
            std::shared_ptr<Grid> grid;
            compat::Slice<double> xs,ys;
            compat::Slice<contracts::Point2> depths;
        };
        std::map<std::uint32_t,TorsoSupport> torsoSupports;
        std::map<std::uint32_t,std::uint32_t> torsoSupportByGrid;
        std::map<std::uint32_t,std::string> articulatedOwners;
        std::map<std::string,Json> segmentReferences;
        std::set<std::uint32_t> segmentParts,shoulderReceivers;
        for (std::size_t pairIndex=0;pairIndex<pairs.size();++pairIndex) {
            const auto& pair=pairs[pairIndex];
            const auto source=uuid(indexNative(pair,"source")),target=uuid(indexNative(pair,"target"));
            const auto part=std::dynamic_pointer_cast<Part>(puppet->findNodeById(source));
            if (!part || std::ranges::none_of(part->weldedLinks,[&](const auto& link) {
                return link.targetUUID==target && link.weight==0.f;
            })) continue;
            segmentParts.insert(source);
            if (pairIndex<shoulderPairCount && stringGet(pair,"status","")=="applied_readback_verified")
                shoulderReceivers.insert(source);
            if (pairIndex<shoulderPairCount || stringGet(pair,"kind","")=="hip_attachment")
                segmentParts.insert(target);
        }
        for (const auto& target : get(state,"targets",Array{}).sourceArrayValue()) {
            const auto owner=stringGet(target,"owner","");
            const auto separator=owner.find(':');
            const auto grid=uuid(indexNative(target,"grid"));
            if (separator==std::string::npos || !fittedGrids.contains(grid)) continue;
            articulatedOwners.try_emplace(grid,owner);
            if (stringGet(target,"role","")==owner.substr(0,separator) &&
                segmentParts.contains(uuid(indexNative(target,"part"))))
                segmentReferences.try_emplace(owner,target);
        }
        std::map<std::string,SegmentGuide> segmentGuides;
        std::map<std::uint32_t,LimbSupport> limbSupports;
        std::map<std::uint32_t,std::uint32_t> limbSupportByGrid;
        const auto rig=std::dynamic_pointer_cast<RigRoot>(puppet->findNodeById(uuid(indexNative(state,"rigRoot"))));
        if (rig) {
            for (const auto& [owner,target] : segmentReferences) {
                using Bone=ext::nodes::ExDepthBone;
                const auto id=uuid(indexNative(target,"grid"));
                const auto grid=std::dynamic_pointer_cast<Grid>(
                    puppet->findNodeById(id));
                const auto bindingIndex=rig->findBindingIndex(id);
                if (bindingIndex<0 || !grid || !grid->hasValidGrid()) continue;
                const auto& sources=rig->bindings[static_cast<std::size_t>(bindingIndex)].sourceBoneUuids;
                std::vector<std::shared_ptr<Bone>> chain;
                for (const auto source : sources) {
                    std::vector<std::shared_ptr<Bone>> path;
                    for (auto bone=std::dynamic_pointer_cast<Bone>(puppet->findNodeById(source));bone;
                        bone=std::dynamic_pointer_cast<Bone>(bone->parentPtr())) {
                        if (std::ranges::find(sources,bone->getUUID())==sources.end()) break;
                        path.push_back(bone);
                    }
                    if (path.size()>chain.size()) chain=std::move(path);
                }
                if (chain.size()<3) continue;
                // Only an articulated chain has a supported proximal segment
                // and a separate moving segment beyond its distal joint.
                using commands::depth::bone::detail::depthBoneNodeRestPosition;
                const auto first=depthBoneNodeRestPosition(rig,chain.back());
                const auto second=depthBoneNodeRestPosition(rig,chain[chain.size()-2]);
                const auto toWorld=grid->transform().matrix(),fromWorld=inverse(toWorld);
                const auto rigToWorld=rig->transform().matrix();
                const auto start=toPlane(rigToWorld,{first.x,first.y});
                const auto end=toPlane(rigToWorld,{second.x,second.y});
                const auto span=distance(start,end);
                if (span<=1.e-6) continue;
                const auto localInfluence=ngRigNumber(get(get(target,"domain",Object{}),"radius",0.));
                const auto influence=distance(toPlane(rigToWorld,{}),toPlane(rigToWorld,{localInfluence,0.}));
                const auto cell=distance(toPlane(toWorld,{}),
                    toPlane(toWorld,{grid->axisX[1]-grid->axisX[0],grid->axisY[1]-grid->axisY[0]}));
                SegmentGuide guide{{start,end,std::min(span*.5,std::max(cell,influence))},{},
                    std::dynamic_pointer_cast<Bone>(chain.back()->parentPtr())};
                compat::Slice<double> xs,ys;
                for (auto coordinate : grid->axisX) xs.append(coordinate);
                for (auto coordinate : grid->axisY) ys.append(coordinate);
                limbSupports.emplace(id,LimbSupport{toWorld,fromWorld,xs,ys,{}});
                for (const auto& [candidate,domain] : articulatedOwners) {
                    if (candidate==id || domain!=owner) continue;
                    const auto other=rig->findBindingIndex(candidate);
                    if (other>=0 && std::ranges::equal(sources,rig->bindings[static_cast<std::size_t>(other)].sourceBoneUuids))
                        limbSupportByGrid.emplace(candidate,id);
                }
                // The upper arm already projects every sample through its own
                // depth binding. Only the hip needs a segment constraint.
                if (owner.starts_with("arm:")) continue;
                for (const auto& parameter : {roll,yawPitch}) {
                    const auto binding=std::dynamic_pointer_cast<Binding>(parameter->getBinding(grid,"deform"));
                    if (!binding) continue;
                    for (unsigned x=0;x<parameter->axisPoints[0].size();++x)
                        for (unsigned y=0;y<parameter->axisPoints[1].size();++y) {
                            const nicxlive::core::param::Vec2u key{x,y};
                            if (!binding->isSet(key)) continue;
                            compat::Slice<contracts::Point2> offsets;
                            for (const auto motion : binding->getValue(key).vertexOffsets)
                                offsets.append(contracts::Point2{motion.x,motion.y});
                            if (offsets.size()!=xs.size()*ys.size()) continue;
                            const auto posed=[&](XY joint) {
                                const auto local=toPlane(fromWorld,joint);
                                const auto d=controls_detail::gridSample(offsets,xs,ys,{local[0],local[1]});
                                return toPlane(toWorld,add(local,{d[0],d[1]}));
                            };
                            const auto posedStart=posed(start);
                            const auto posedEnd=posed(end);
                            if (distance(posedStart,posedEnd)>1.e-6)
                                guide.endpoints.emplace(std::tuple{parameter->getUUID(),x,y},
                                    std::array{posedStart,posedEnd});
                        }
                }
                segmentGuides.emplace(owner,std::move(guide));
            }
            std::set<std::uint32_t> torsoGrids;
            for (const auto& target : get(state,"targets",Array{}).sourceArrayValue()) {
                const auto id=uuid(indexNative(target,"grid"));
                if (!fittedGrids.contains(id) || stringGet(target,"owner","")!="torso") continue;
                torsoGrids.insert(id);
                if (stringGet(target,"chart","")!="body" || stringGet(target,"role","")!="torso" ||
                    torsoSupports.contains(id)) continue;
                const auto grid=std::dynamic_pointer_cast<Grid>(puppet->findNodeById(id));
                if (!grid || !grid->hasValidGrid() || rig->findBindingIndex(id)<0) continue;
                const auto depths=ngRigNumbers(get(target,"depth_model_units",Array{}));
                if (depths.size()!=grid->cols()*grid->rows()) continue;
                TorsoSupport surface{grid,{},{},{}};
                for (const auto x : grid->axisX) surface.xs.append(x);
                for (const auto y : grid->axisY) surface.ys.append(y);
                for (const auto z : depths) surface.depths.append(contracts::Point2{z,0.});
                torsoSupports.emplace(id,std::move(surface));
            }
            for (const auto id : torsoGrids) {
                if (torsoSupports.contains(id) || backGrids.contains(id)) continue;
                const auto grid=std::dynamic_pointer_cast<Grid>(puppet->findNodeById(id));
                const auto index=rig->findBindingIndex(id);
                if (index<0 || !grid || !grid->hasValidGrid()) continue;
                const auto& bones=rig->bindings[static_cast<std::size_t>(index)].sourceBoneUuids;
                if (bones.empty()) continue;
                double best=0.;
                for (const auto& [source,surface] : torsoSupports) {
                    const auto primary=rig->findBindingIndex(source);
                    const auto& sources=rig->bindings[static_cast<std::size_t>(primary)].sourceBoneUuids;
                    if (!std::ranges::all_of(bones,[&](auto bone) {
                            return std::ranges::find(sources,bone)!=sources.end();
                        })) continue;
                    const auto map=inverse(surface.grid->transform().matrix())*grid->transform().matrix();
                    const auto a=toPlane(map,{grid->axisX[0],grid->axisY[0]});
                    const auto b=toPlane(map,{grid->axisX[grid->cols()-1],grid->axisY[grid->rows()-1]});
                    const auto overlap=[](double a,double b,const compat::Slice<double>& axis) {
                        return std::max(0.,std::min(std::max(a,b),axis[axis.size()-1])-
                            std::max(std::min(a,b),axis[0]));
                    };
                    const auto area=overlap(a[0],b[0],surface.xs)*overlap(a[1],b[1],surface.ys);
                    if (area<=best) continue;
                    best=area;
                    torsoSupportByGrid[id]=source;
                }
            }
        }
        for (const auto& outline : get(state,"fitted_body_outlines",Array{}).sourceArrayValue())
            if (torsoSupportByGrid.contains(uuid(indexNative(outline,"grid"))))
                torsoSupportedParts.append(uuid(indexNative(outline,"part")));
        // Keep the exact support chosen for the grid when following a
        // separate upper garment through the later Part-only weld pass.
        std::map<std::uint32_t,std::uint32_t> trunkParts,attachment;
        for (const auto& material : get(state,"materials",Array{}).sourceArrayValue()) {
            if (const auto support=material.sourceObjectRef().if_contains("support_part"))
                attachment.emplace(uuid(indexNative(material,"uuid")),uuid(*support));
        }
        const auto targets=get(state,"targets",Array{}).sourceArrayValue();
        for (const auto& t : targets) {
            const auto grid=uuid(indexNative(t,"grid"));
            const auto part=uuid(indexNative(t,"part"));
            if (torsoSupports.contains(grid) && shoulderReceivers.contains(part) &&
                stringGet(t,"role","")=="torso" && stringGet(t,"chart","")=="body")
                trunkParts.try_emplace(grid,part);
        }
        for (const auto& t : targets) {
            const auto grid=uuid(indexNative(t,"grid"));
            const auto support=torsoSupportByGrid.find(grid);
            if (support==torsoSupportByGrid.end() || !trunkParts.contains(support->second) ||
                stringGet(t,"owner","")!="torso" || stringGet(t,"role","")!="bodice") continue;
            // A trim belongs to its panel. A constructed panel is already
            // constrained by its sewn edge (for example the sleeve cap).
            // Never impose a second surface across that attachment.
            const auto id=uuid(indexNative(t,"part"));
            const auto body=trunkParts.at(support->second);
            if (attachment.contains(id) && attachment.at(id)!=body) continue;
            const auto part=std::dynamic_pointer_cast<Part>(puppet->findNodeById(id));
            if (!part || std::ranges::any_of(part->weldedLinks,[](const auto& link) {
                return link.weight==0.f && std::ranges::any_of(link.indices,[](auto index) { return index>=0; });
            })) continue;
            Json contact=Object{};
            assignNative(contact,"part",id);
            assignNative(contact,"contact_surface",body);
            upperContacts.append(contact);
        }
        std::map<std::uint32_t,std::vector<SeamBlend>> seams;
        std::map<std::uint32_t,std::shared_ptr<ext::nodes::ExDepthBone>> pelvisByGrid;
        // Shoulder correspondences belong to the two Part meshes. Transferring
        // them into the shared torso grid would also move the neck and every
        // garment sampling that surface. The Part contour pass already uses
        // the welded positions and checks the transition faces.
        for (std::size_t index=shoulderPairCount;index<pairs.size();++index) {
            const auto& pair=pairs[index];
            const auto source=uuid(indexNative(pair,"source")),target=uuid(indexNative(pair,"target"));
            if (!gridByPart.contains(source) || !gridByPart.contains(target)) continue;
            const auto part=std::dynamic_pointer_cast<Part>(puppet->findNodeById(source));
            // Match the direction of the Part weld: the target drives the source.
            // At the hips the shared pelvis instead supports both thigh roots.
            const bool hip=stringGet(pair,"kind","")=="hip_attachment";
            const auto receiverId=gridByPart.at(hip ? target : source);
            const auto donorId=gridByPart.at(hip ? source : target);
            // A three-way weld shares vertices, not an additional grid driver.
            if (get(pair,"shared_join",false).as_bool()) continue;
            // Never feed arm motion back into the torso if a jacket shares
            // its grid. The Part weld still applies to the jacket itself.
            if (get(pair,"sleeve_join",false).as_bool() && torsoSupports.contains(receiverId)) continue;
            if (receiverId==donorId || !fittedGrids.contains(receiverId) || !fittedGrids.contains(donorId)) continue;
            const auto receiver=std::dynamic_pointer_cast<Grid>(puppet->findNodeById(receiverId));
            const auto donor=std::dynamic_pointer_cast<Grid>(puppet->findNodeById(donorId));
            if (!part || !receiver || !donor || !receiver->hasValidGrid() || !donor->hasValidGrid()) continue;
            const auto link=std::ranges::find_if(part->weldedLinks,[&](const auto& item) {
                return item.targetUUID==target && item.weight==0.f;
            });
            if (link==part->weldedLinks.end()) continue;
            const auto paired=[&](std::size_t vertex) {
                return vertex<link->indices.size() && link->indices[vertex]>=0;
            };
            const auto& faces=part->getMesh().indices;
            bool hasTransition=false;
            for (std::size_t i=0;i+2<faces.size();i+=3) {
                const auto count=unsigned(paired(faces[i]))+paired(faces[i+1])+paired(faces[i+2]);
                if (count>0 && count<3) {
                    hasTransition=true;
                    break;
                }
            }
            if (!hasTransition) continue;
            const auto receiverToWorld=receiver->transform().matrix(),donorToWorld=donor->transform().matrix();
            const auto partToReceiver=inverse(receiverToWorld)*part->transform().matrix();
            std::vector<XY> anchors;
            const auto verts=part->getVertices();
            for (std::size_t i=0;i<verts.size();++i) if (paired(i)) {
                const auto p=verts.at(i);
                anchors.push_back(toPlane(partToReceiver,{p.x,p.y}));
            }
            if (anchors.empty()) continue;
            XY lo=anchors.front(),hi=lo;
            for (const auto p : anchors) for (std::size_t axis=0;axis<2;++axis) {
                lo[axis]=std::min(lo[axis],p[axis]);
                hi[axis]=std::max(hi[axis],p[axis]);
            }
            const auto donorFromReceiver=inverse(donorToWorld)*receiverToWorld;
            const bool carriesSurface=stringGet(pair,"kind","")=="garment_attachment" &&
                !get(pair,"sleeve_join",false).as_bool() && !get(pair,"layer_join",false).as_bool();
            SeamBlend blend{donor,inverse(donorFromReceiver),{},{},0.,carriesSurface,hip,{}};
            const auto grid=receiver->getVertices(),donorVertices=donor->getVertices();
            for (std::size_t col=0;col<donor->cols();++col) blend.xs.append(donorVertices.at(col).x);
            for (std::size_t row=0;row<donor->rows();++row) blend.ys.append(donorVertices.at(row*donor->cols()).y);
            const auto cell=std::hypot((grid.at(grid.size()-1).x-grid.at(0).x)/(receiver->cols()-1),
                (grid.at(grid.size()-1).y-grid.at(0).y)/(receiver->rows()-1));
            const auto radius=std::max<double>(cell,.5*std::max(hi[0]-lo[0],hi[1]-lo[1]));
            if (radius<=0.) continue;
            blend.radius=radius;
            // Follow the entire cross-section through the last hip contact. Switching
            // nearest anchors across a thigh would bend horizontal bands on the leg.
            // Release the contact along the bone, reaching zero at the knee.
            const auto owner=articulatedOwners.find(receiverId);
            const auto leg=owner==articulatedOwners.end() ? segmentGuides.end() : segmentGuides.find(owner->second);
            std::optional<BoneSegment> thigh;
            double release=0.;
            if (hip && leg!=segmentGuides.end() && leg->second.parent && torsoSupports.contains(donorId)) {
                const auto& sources=rig->bindings[static_cast<std::size_t>(rig->findBindingIndex(donorId))].sourceBoneUuids;
                const auto& parent=leg->second.parent;
                if (std::ranges::find(sources,parent->getUUID())!=sources.end()) {
                    pelvisByGrid.emplace(donorId,parent);
                    const auto& frame=leg->second.frame;
                    const auto local=inverse(receiverToWorld);
                    thigh=BoneSegment{toPlane(local,frame.start),toPlane(local,frame.end),0.};
                    for (const auto p : anchors) release=std::max(release,thigh->station(p));
                    const auto length=distance(thigh->start,thigh->end);
                    release=std::min(release+cell,std::max(0.,length-cell));
                    blend.radius=length-release;
                    if (blend.radius<=1.e-6) continue;
                }
            }
            for (std::size_t i=0;i<grid.size();++i) {
                const auto v=grid.at(i);
                const XY p{v.x,v.y};
                if (thigh) {
                    const auto q=toPlane(donorFromReceiver,p);
                    const auto gap=std::max(0.,thigh->station(p)-release);
                    blend.samples.push_back({{q[0],q[1]},{p[0],p[1]},gap,gap});
                    continue;
                }
                const auto nearest=std::ranges::min_element(anchors,{},[&](XY q) { return distance(p,q); });
                const auto length=distance(p,*nearest);
                const auto contact=length>cell ? add(*nearest,add(p,*nearest,-1.),cell/length) : p;
                const auto q=toPlane(donorFromReceiver,contact);
                blend.samples.push_back({{q[0],q[1]},{contact[0],contact[1]},std::max(0.,length-cell),length});
            }
            seams[receiverId].push_back(std::move(blend));
        }
        // Move the receive-side neighborhood before runtime Welding pulls
        // its paired points. A donor can itself receive motion at another seam.
        std::vector<std::uint32_t> ordered;
        std::set<std::uint32_t> processed;
        while (!pending.empty()) {
            const auto next=std::ranges::find_if(pending,[&](auto id) {
                if (const auto support=limbSupportByGrid.find(id);support!=limbSupportByGrid.end() &&
                    !processed.contains(support->second)) return false;
                if (const auto support=torsoSupportByGrid.find(id);support!=torsoSupportByGrid.end() &&
                    !processed.contains(support->second)) return false;
                const auto found=seams.find(id);
                return found==seams.end() || std::ranges::all_of(found->second,[&](const SeamBlend& seam) {
                    return processed.contains(seam.donor->getUUID());
                });
            });
            enforceNative(next!=pending.end(),"Fitted Welding has cyclic projection dependencies",1078);
            processed.insert(*next);
            ordered.push_back(*next);
            pending.erase(next);
        }
        for (const auto id : ordered) {
            ngRigCheckpoint(task);
            const auto grid=std::dynamic_pointer_cast<Grid>(puppet->findNodeById(id));
            if (!grid || !grid->hasValidGrid()) continue;
            const SegmentGuide* segment=nullptr;
            if (const auto owner=articulatedOwners.find(id);owner!=articulatedOwners.end())
                if (const auto guide=segmentGuides.find(owner->second);guide!=segmentGuides.end())
                    segment=&guide->second;
            LimbSupport* primary=nullptr;
            if (const auto found=limbSupports.find(id);found!=limbSupports.end()) primary=&found->second;
            const LimbSupport* support=nullptr;
            if (const auto found=limbSupportByGrid.find(id);found!=limbSupportByGrid.end())
                support=&limbSupports.at(found->second);
            const TorsoSupport* torso=nullptr;
            if (const auto found=torsoSupportByGrid.find(id);found!=torsoSupportByGrid.end())
                torso=&torsoSupports.at(found->second);
            const auto toWorld=grid->transform().matrix(),fromWorld=inverse(toWorld);
            const auto pelvis=pelvisByGrid.find(id);
            std::vector<contracts::Point2> supportPoints;
            const auto verts=grid->getVertices();
            std::vector<XY> rest;
            for (std::size_t i=0;i<verts.size();++i) {
                const auto p=verts.at(i);
                rest.push_back({p.x,p.y});
                if (support) {
                    const auto point=toPlane(support->fromWorld*toWorld,rest.back());
                    supportPoints.push_back({point[0],point[1]});
                }
            }
            std::vector<double> segmentStations;
            if (segment) for (auto point : rest)
                segmentStations.push_back(segment->frame.station(toPlane(toWorld,point)));
            // The head and the top of the neck share a driver. Bind in rest
            // space, before the clothing and welded limbs sample this grid.
            // Keep each transverse section coherent down to the shoulders.
            std::vector<double> headWeights;
            std::shared_ptr<ext::nodes::ExDepthBone> head;
            std::shared_ptr<ext::nodes::ExDepthBone> chest;
            std::vector<ClavicleFrame::Sample> clavicle;
            if (rig && !task->targetScope() && upperGrids.contains(id)) {
                const auto targets=rigTargets(task,state);
                const auto joint=[&](std::string_view endpoint) {
                    return commands::depth::bone::detail::depthBoneNodeRestPosition(
                        rig,rigBone(rig,*targets,endpoint));
                };
                const auto base=joint("rig/bone/head_root"),sternum=joint("rig/bone/neck_base");
                const auto left=joint("rig/bone/elbow.L"),right=joint("rig/bone/elbow.R");
                const ext::JointFalloff field(base,sternum,left,right);
                const auto socket=joint("rig/bone/head_top");
                if (neckGrids.contains(id) || neckGarments.contains(id))
                    head=rigBone(rig,*targets,"rig/bone/head_top");
                chest=rigBone(rig,*targets,"rig/bone/neck_base");
                const ClavicleFrame frame(field,sternum,left,right);
                const auto toRig=inverse(rig->transform().matrix())*toWorld;
                const auto profile=neckSupport.find(id);
                const bool fittedFront=profile!=neckSupport.end() && profile->second.size()==rest.size();
                for (const auto p : rest) {
                    const auto q=toPlane(toRig,p);
                    clavicle.push_back(frame.sample(q,fittedFront ? profile->second[clavicle.size()] : missing));
                    if (head) headWeights.push_back(field.weight(q[0],q[1],socket));
                }
            }
            std::vector<contracts::Point2> torsoContacts;
            std::vector<XYZ> contactDepths;
            std::vector<double> pelvisWeights;
            if (pelvis!=pelvisByGrid.end()) {
                const auto& bone=pelvis->second;
                const BoneSegment axis{{bone->restHead.x,bone->restHead.y},{bone->restTail.x,bone->restTail.y},0.};
                auto length=distance(axis.start,axis.end);
                // Spread the transition over the supported spine, not just the waist seam.
                const auto& binding=rig->bindings[static_cast<std::size_t>(rig->findBindingIndex(id))];
                if (length>1.e-6) for (const auto source : binding.sourceBoneUuids) {
                    const auto child=std::dynamic_pointer_cast<ext::nodes::ExDepthBone>(puppet->findNodeById(source));
                    if (child && child->parentPtr()==bone)
                        length=std::max(length,axis.station({child->restTail.x,child->restTail.y}));
                }
                const auto toRig=inverse(rig->transform().matrix())*toWorld;
                const auto& depths=torsoSupports.at(id).depths;
                if (length>1.e-6) for (std::size_t i=0;i<rest.size();++i) {
                    const auto p=toPlane(toRig,rest[i]);
                    contactDepths.push_back({p[0],p[1],depths[i][0]});
                    pelvisWeights.push_back(jointFade(1.-axis.station(p)/length));
                }
            }
            Matrix fromTorso;
            if (torso) {
                const auto torsoToWorld=torso->grid->transform().matrix();
                fromTorso=fromWorld*torsoToWorld;
                const auto toTorso=inverse(torsoToWorld)*toWorld;
                const auto torsoToRig=inverse(rig->transform().matrix())*torsoToWorld;
                for (const auto point : rest) {
                    const auto q=toPlane(toTorso,point);
                    const contracts::Point2 contact{
                        std::clamp(q[0],torso->xs[0],torso->xs[torso->xs.size()-1]),
                        std::clamp(q[1],torso->ys[0],torso->ys[torso->ys.size()-1])};
                    const auto xy=toPlane(torsoToRig,{contact[0],contact[1]});
                    const auto z=controls_detail::gridSample(torso->depths,torso->xs,torso->ys,contact)[0];
                    torsoContacts.push_back(contact);
                    contactDepths.push_back({xy[0],xy[1],z});
                }
            }
            compat::Slice<double> xs,ys;
            if (seams.contains(id)) {
                for (auto coordinate : grid->axisX) xs.append(coordinate);
                for (auto coordinate : grid->axisY) ys.append(coordinate);
            }
            std::vector<GridCorner> constraints;
            for (std::size_t y=1;y<grid->rows();++y) for (std::size_t x=1;x<grid->cols();++x) {
                const auto d=y*grid->cols()+x,c=d-1,b=d-grid->cols(),a=b-1;
                const auto w=1./(rest[b][0]-rest[a][0]),h=1./(rest[c][1]-rest[a][1]);
                // A bilinear grid's interior Jacobian interpolates its
                // corner Jacobians, so it suffices to constrain the corners.
                constraints.insert(constraints.end(),{{a,b,c,w,h},{b,a,d,-w,h},{c,d,a,w,-h},{d,c,b,-w,-h}});
            }
            std::vector<StretchElement> stretch;
            if (support || torso || chest) for (const auto& c : constraints) {
                if (!support && !torso && clavicle[c.origin].ribCage<=0.) continue;
                stretch.push_back({{c.origin,c.horizontal,c.vertical},{c.inverseWidth,0.},{0.,c.inverseHeight}});
            }
            std::vector<std::vector<XY>> rolled{rest};
            std::size_t changes=0;
            for (const auto& parameter : {roll,yawPitch}) {
                const auto binding=std::dynamic_pointer_cast<Binding>(parameter->getBinding(grid,"deform"));
                if (!binding) continue;
                const auto torsoBinding=torso ? std::dynamic_pointer_cast<Binding>(
                    parameter->getBinding(torso->grid,"deform")) : nullptr;
                std::vector<std::pair<const SeamBlend*,std::shared_ptr<Binding>>> drivers;
                if (const auto found=seams.find(id);found!=seams.end()) for (const auto& seam : found->second)
                    if (auto driver=std::dynamic_pointer_cast<Binding>(parameter->getBinding(seam.donor,"deform")))
                        drivers.emplace_back(&seam,std::move(driver));
                const auto neutral=parameter->findClosestKeypoint(parameter->defaults);
                bool rebuild=false;
                for (unsigned x=0;x<parameter->axisPoints[0].size();++x)
                    for (unsigned y=0;y<parameter->axisPoints[1].size();++y) {
                        const nicxlive::core::param::Vec2u key{x,y};
                        if ((key.x==neutral.x && key.y==neutral.y) || !binding->isSet(key)) continue;
                        auto value=nicxlive::core::param::cloneBindingValue(binding->getValue(key));
                        if (value.vertexOffsets.size()!=rest.size()) continue;
                        std::vector<XY> offsets;
                        for (const auto v : value.vertexOffsets) offsets.push_back({v.x,v.y});
                        const PoseKey poseKey{parameter->getUUID(),x,y};
                        const auto original=primary ? offsets : std::vector<XY>{};
                        // Compare the actual offsets at each rule boundary. Zero
                        // displacements distinguish a pass-through from a write.
                        auto previous=offsets;
                        const auto record=[&](const char* rule,std::uint32_t driver=0) {
                            double maximum=0.;
                            std::size_t moved=0;
                            for (std::size_t i=0;i<offsets.size();++i) {
                                const auto d=distance(previous[i],offsets[i]);
                                maximum=std::max(maximum,d);
                                if (d>1.e-6) ++moved;
                            }
                            Json item=Object{};
                            assignNative(item,"grid",id);
                            assignNative(item,"rule",core::settings::SettingsString(nativeText({rule})));
                            assignNative(item,"parameter",parameter->getUUID());
                            assignNative(item,"x",x);
                            assignNative(item,"y",y);
                            if (driver) assignNative(item,"driver",driver);
                            assignNative(item,"moved",moved);
                            assignNative(item,"max",maximum);
                            if (std::string_view(rule)=="seam_transfer") {
                                Array donors;
                                for (const auto& [seam,binding] : drivers)
                                    if (binding->isSet(key)) donors.append(seam->donor->getUUID());
                                assignNative(item,"drivers",donors);
                            }
                            gridOperations.append(item);
                            previous=offsets;
                        };
                        if (support) {
                            if (const auto correction=support->corrections.find(poseKey);correction!=support->corrections.end()) {
                                const auto map=fromWorld*support->toWorld;
                                const auto origin=toPlane(map,{});
                                // The artwork keeps its own fitted depth. Copy the
                                // anatomical correction, including the joint seam.
                                for (std::size_t i=0;i<offsets.size();++i) {
                                    const auto d=controls_detail::gridSample(correction->second,support->xs,support->ys,supportPoints[i]);
                                    offsets[i]=add(offsets[i],add(toPlane(map,{d[0],d[1]}),origin,-1.));
                                }
                                record("limb_support",limbSupportByGrid.at(id));
                            }
                        } else if ((!primary || segment) && pelvisWeights.empty() &&
                                (!torsoBinding || !torsoBinding->isSet(key))) {
                            smoothFittedGrid(rest,grid->cols(),offsets);
                            record("smooth_grid");
                        }
                        if (segment && !support) if (const auto pose=segment->endpoints.find(poseKey);
                            pose!=segment->endpoints.end()) {
                            const auto length=distance(segment->frame.start,segment->frame.end);
                            const auto radius=segment->frame.jointRadius;
                            auto [start,end]=pose->second;
                            for (const auto& [seam,driver] : drivers) {
                                if (!seam->limbAttachment || !driver->isSet(key)) continue;
                                const auto donorToWorld=toWorld*seam->receiverFromDonor;
                                const auto joint=toPlane(inverse(donorToWorld),segment->frame.start);
                                compat::Slice<contracts::Point2> donorOffsets;
                                for (const auto motion : driver->getValue(key).vertexOffsets)
                                    donorOffsets.append(contracts::Point2{motion.x,motion.y});
                                const auto d=controls_detail::gridSample(
                                    donorOffsets,seam->xs,seam->ys,{joint[0],joint[1]});
                                // Align the proximal joint to the torso while keeping
                                // the projected elbow or knee at its original position.
                                const auto proximal=toPlane(donorToWorld,add(joint,{d[0],d[1]}));
                                if (distance(proximal,end)>1.e-6) start=proximal;
                                break;
                            }
                            for (std::size_t i=0;i<offsets.size();++i) {
                                const auto gain=jointFade((length+radius-segmentStations[i])/radius);
                                if (gain<=0.) continue;
                                const auto point=segment->frame.transport(toPlane(toWorld,rest[i]),start,end);
                                const auto motion=add(toPlane(fromWorld,point),rest[i],-1.);
                                offsets[i]=add(offsets[i],add(motion,offsets[i],-1.),gain);
                            }
                        }
                        if (segment && !support && segment->endpoints.contains(poseKey)) record("segment_transport");
                        const auto projectContact=[&](commands::depth::bone::DepthBoneGpuOffsetPacket& packet) {
                            auto depth=rig->bindings[static_cast<std::size_t>(rig->findBindingIndex(id))];
                            if (!pelvisWeights.empty())
                                depth.sourceBoneUuids=compat::Slice<std::uint64_t>{pelvis->second->getUUID()};
                            const auto source=depth.sourceSetting(depth.sourceBoneUuids[0]);
                            compat::RetainedStringSlice error;
                            enforceNativeLazy(commands::depth::bone::ngBuildDepthBoneGpuOffsetPacket(
                                rig,&depth,grid,parameter,{x,y},packet,error,false,false),
                                [&] { return nativeText({error.view()}); },__LINE__);
                            return projectContourSamples(packet,contactDepths,toWorld,
                                source.depthScale,source.depthOffset*packet.worldScale,task);
                        };
                        std::vector<XY> shared;
                        if (!pelvisWeights.empty()) {
                            // Project the front at its fitted depth with the common hip parent.
                            // Clothing then inherits this same motion at the contact depth.
                            commands::depth::bone::DepthBoneGpuOffsetPacket packet;
                            const auto projected=projectContact(packet);
                            for (std::size_t i=0;i<offsets.size();++i) {
                                const auto motion=add(toPlane(fromWorld,projected[i]),rest[i],-1.);
                                offsets[i]=add(offsets[i],add(motion,offsets[i],-1.),pelvisWeights[i]);
                            }
                            smoothFittedGrid(rest,grid->cols(),offsets);
                            record("pelvis_contact",pelvis->second->getUUID());
                        } else if (torsoBinding && torsoBinding->isSet(key)) {
                            compat::Slice<contracts::Point2> donorOffsets;
                            for (const auto motion : torsoBinding->getValue(key).vertexOffsets)
                                donorOffsets.append(contracts::Point2{motion.x,motion.y});
                            commands::depth::bone::DepthBoneGpuOffsetPacket packet;
                            const auto projected=projectContact(packet);
                            const auto origin=toPlane(fromTorso,{});
                            shared.reserve(offsets.size());
                            // Reuse the finished body motion at the contact depth.
                            // Only the receiver's relative motion beyond that contact is retained.
                            for (std::size_t i=0;i<offsets.size();++i) {
                                const auto donor=controls_detail::gridSample(
                                    donorOffsets,torso->xs,torso->ys,torsoContacts[i]);
                                shared.push_back(add(toPlane(fromTorso,{donor[0],donor[1]}),origin,-1.));
                                const auto& p=contactDepths[i];
                                const auto contact=ngTransformHomogeneousPoint(packet.rootToTarget,
                                    {float(p[0]),float(p[1]),float(p[2])});
                                const auto nativeMotion=add(toPlane(fromWorld,projected[i]),{contact.x,contact.y},-1.);
                                offsets[i]=add(offsets[i],nativeMotion,-1.);
                            }
                            smoothFittedGrid(rest,grid->cols(),offsets);
                            for (std::size_t i=0;i<offsets.size();++i) offsets[i]=add(offsets[i],shared[i]);
                            record("torso_contact",torso->grid->getUUID());
                        }
                        std::vector<double> ribSupport;
                        if (chest) {
                            const auto pose=commands::depth::bone::detail::buildDepthRigRuntime(rig,parameter,{x,y});
                            const auto map=fromWorld*rig->transform().matrix();
                            const auto skin=map*pose.at(chest->getUUID())->skinMatrix;
                            const bool garment=neckGarments.contains(id);
                            if (parameter==yawPitch && (!torso || garment)) {
                                // Foreshortening of the chest plane is legitimate.
                                // Allow another 45 degrees of surface slope for bust
                                // and fabric relief, then distribute excess strain.
                                const auto plane=skin*inverse(rig->transform().matrix())*toWorld;
                                const auto origin=toPlane(plane,{});
                                const GridGradient projection{add(toPlane(plane,{1.,0.}),origin,-1.),
                                    add(toPlane(plane,{0.,1.}),origin,-1.)};
                                for (std::size_t i=0;i<clavicle.size();++i) {
                                    // At the neck socket motion becomes translation. Do not
                                    // allow a second foreshortening on an attached panel.
                                    const double socket=garment ? headWeights[i] : 0.;
                                    const double projectedScale=std::lerp(projection.minimumStretch(),1.,socket);
                                    const auto floor=std::max(minimumGridStretch,projectedScale/std::sqrt(2.));
                                    const double coverage=torso ? clavicle[i].weight : clavicle[i].ribCage;
                                    ribSupport.push_back(std::lerp(minimumGridStretch,floor,coverage));
                                }
                            }
                            // The outer collar rests on the shoulder. Its support
                            // is the finished trunk grid, including on a painting
                            // without a separate upper arm. The Part weld below
                            // contributes only the residual at the sewn edge.
                            // A continuous dress can share a sheet with its skirt.
                            // Use the finished torso projection (including the
                            // socket) above the bust and release it below the ribs.
                            const bool covered=continuousPanels.contains(id) && !shared.empty();
                            const bool onShoulder=necklines.contains(id) && !shared.empty();
                            for (std::size_t i=0;i<offsets.size();++i) {
                                if (covered) {
                                    offsets[i]=add(offsets[i],add(shared[i],offsets[i],-1.),clavicle[i].ribCage);
                                    continue;
                                }
                                const auto& q=clavicle[i].point;
                                const auto weight=clavicle[i].weight;
                                if (weight<=0.) continue;
                                const auto p=ngTransformHomogeneousPoint(skin,{float(q[0]),float(q[1]),float(q[2])});
                                const auto motion=add({p.x,p.y},rest[i],-1.);
                                offsets[i]=add(offsets[i],add(motion,offsets[i],-1.),weight);
                            }
                            if (covered) record("upper_garment_contact",torso->grid->getUUID());
                            else record(garment ? "fitted_neck_and_clavicle" : "clavicle_support",chest->getUUID());
                            if (!covered && head && parameter==yawPitch) {
                                const auto driver=pose.at(head->getUUID());
                                const auto a=ngTransformHomogeneousPoint(map,driver->restHead);
                                const auto b=ngTransformHomogeneousPoint(map,driver->worldHead);
                                const XY motion{b.x-a.x,b.y-a.y};
                                for (std::size_t i=0;i<offsets.size();++i)
                                    offsets[i]=add(offsets[i],add(motion,offsets[i],-1.),headWeights[i]);
                                record("head_attachment",head->getUUID());
                            }
                            // The donor already includes socket motion. Transfer
                            // its final displacement only once at the shoulder.
                            if (!covered && onShoulder) {
                                for (std::size_t i=0;i<offsets.size();++i) {
                                    const auto gain=clavicle[i].shoulder*clavicle[i].weight;
                                    offsets[i]=add(offsets[i],add(shared[i],offsets[i],-1.),gain);
                                }
                                record("collar_shoulder_contact",torso->grid->getUUID());
                            }
                        }
                        std::vector<XY> delta;
                        std::vector<double> weights,nearestContact;
                        std::vector<bool> carried;
                        compat::Slice<contracts::Point2> receiverOffsets;
                        if (!drivers.empty()) {
                            delta.resize(offsets.size());
                            weights.resize(offsets.size());
                            carried.resize(offsets.size());
                            nearestContact.resize(offsets.size(),std::numeric_limits<double>::infinity());
                            for (const auto motion : offsets)
                                receiverOffsets.append(contracts::Point2{motion[0],motion[1]});
                        }
                        for (const auto& [seam,driver] : drivers) {
                            if (!driver->isSet(key)) continue;
                            compat::Slice<contracts::Point2> donorOffsets;
                            for (const auto p : driver->getValue(key).vertexOffsets)
                                donorOffsets.append(contracts::Point2{p.x,p.y});
                            const auto origin=toPlane(seam->receiverFromDonor,{});
                            std::vector<XY> corrections;
                            corrections.reserve(offsets.size());
                            double seamMotion=0.;
                            for (std::size_t i=0;i<offsets.size();++i) {
                                const auto& sample=seam->samples[i];
                                const auto motion=controls_detail::gridSample(
                                    donorOffsets,seam->xs,seam->ys,sample.donorPoint);
                                const auto anchor=add(toPlane(seam->receiverFromDonor,{motion[0],motion[1]}),origin,-1.);
                                // Outside the shared overlap, extend the
                                // displacement difference at its boundary.
                                auto receiver=offsets[i];
                                if (sample.distance!=0.) {
                                    const auto sampled=controls_detail::gridSample(receiverOffsets,xs,ys,sample.receiverPoint);
                                    receiver={sampled[0],sampled[1]};
                                }
                                const auto correction=add(anchor,receiver,-1.);
                                corrections.push_back(correction);
                                if (sample.distance==0.)
                                    seamMotion=std::max(seamMotion,std::hypot(correction[0],correction[1]));
                            }
                            // A larger movement needs a longer transition.
                            // The maximum slope of the cubic taper is 1.5.
                            // The paired overlap takes the donor's full motion.
                            // Only the surrounding, unpaired region tapers.
                            // A limb already follows the torso at its proximal joint.
                            const auto radius=seam->limbAttachment ? seam->radius :
                                std::max(seam->radius,1.5*seamMotion/(1.-minimumGridStretch));
                            for (std::size_t i=0;i<offsets.size();++i) {
                                const auto& sample=seam->samples[i];
                                if (sample.distance==0.) {
                                    if (sample.anchorDistance>=nearestContact[i]) continue;
                                    nearestContact[i]=sample.anchorDistance;
                                    delta[i]=corrections[i];
                                    weights[i]=1.;
                                    continue;
                                }
                                if (std::isfinite(nearestContact[i])) continue;
                                if (sample.distance>=radius && !seam->carriesSurface) continue;
                                const auto ratio=sample.distance/radius;
                                // Attached cloth keeps the movement of its anchor
                                // across the panel, in addition to its own depth.
                                const auto gain=seam->carriesSurface ? 1./(1.+ratio*ratio) : 1.-jointFade(ratio);
                                delta[i]=add(delta[i],corrections[i],gain);
                                weights[i]+=gain;
                                if (seam->carriesSurface) carried[i]=true;
                            }
                        }
                        for (std::size_t i=0;i<delta.size();++i)
                            offsets[i]=add(offsets[i],delta[i],1./(carried[i] ? weights[i] : std::max(1.,weights[i])));
                        if (!drivers.empty()) record("seam_transfer");
                        const auto bases=std::span<const std::vector<XY>>(rolled).first(
                            parameter==roll ? 1 : rolled.size());
                        // Secondary surfaces combine a depth projection with
                        // motion sampled from another grid. Keep established
                        // seams authoritative on attached torso panels.
                        if (!stretch.empty() && (support || drivers.empty())) {
                            relaxSurfaceStretch(stretch,std::vector<bool>(rest.size()),offsets);
                            record("limit_stretch");
                        }
                        repairGridFolds(bases,constraints,rest,offsets,ribSupport);
                        if (!ribSupport.empty()) record("rib_cage_support_and_fold_repair",chest->getUUID());
                        else record("repair_folds");
                        if (primary) {
                            auto& correction=primary->corrections[poseKey];
                            for (std::size_t i=0;i<offsets.size();++i) {
                                const auto d=add(offsets[i],original[i],-1.);
                                correction.append(contracts::Point2{d[0],d[1]});
                            }
                        }
                        for (std::size_t i=0;i<offsets.size();++i)
                            value.vertexOffsets[i]={float(offsets[i][0]),float(offsets[i][1])};
                        binding->setValue(key,value);
                        rebuild=true;
                        ++changes;
                        if (parameter==roll) {
                            auto& base=rolled.emplace_back(rest);
                            for (std::size_t i=0;i<offsets.size();++i) base[i]=add(base[i],offsets[i]);
                        }
                    }
                if (rebuild) binding->reInterpolate();
            }
            if (changes) {
                Json row=Object{};
                assignNative(row,"grid",id);
                assignNative(row,"keys",changes);
                repaired.append(row);
            }
        }
        Array legRoll;
        for (auto record : get(state,"native_leg_roll_keys",Array{}).sourceArrayValue()) {
            const auto grid=puppet->findNodeById(uuid(indexNative(record,"grid")));
            const auto key=ngRigNumbers(indexNative(record,"key"));
            const auto binding=std::dynamic_pointer_cast<Binding>(roll->getBinding(grid,"deform"));
            const auto pose=binding->getValue({unsigned(key[0]),unsigned(key[1])}).vertexOffsets;
            Array offsets;
            for (const auto p : pose) { offsets.append(double(p.x)); offsets.append(double(p.y)); }
            assignNative(record,"offsets",offsets);
            legRoll.append(record);
        }
        if (!legRoll.empty()) assignNative(state,"native_leg_roll_keys",legRoll);
        puppet->update();
    });
    assignNative(state,"body_grid_fold_repairs",repaired);
    assignNative(state,"grid_operations",gridOperations);
    assignNative(state,"torso_supported_parts",torsoSupportedParts);
    assignNative(state,"upper_surface_contacts",upperContacts);
    return state;
}

namespace {
// A lock can pass behind the cheek and still fall in front of the torso.
// Resolve that second occlusion in the fitted rig frame. Do not reparent
// the lock or use the depth of a panel behind a transparent pixel.
std::vector<double> sideHairClearance(const Json& target,const Json& hair,Grid& lock,
        const std::map<std::uint32_t,BodyField>& fields,
        const std::map<std::uint32_t,std::pair<Array,Array>>& written,
        const PuppetRef& puppet,Matrix puppetToRig,double socketY,Array& applied) {
    if (stringGet(target,"role","")!="hair_side" ||
            ngRigNumber(get(target,"hair_depth_side_of_face",0))>=0. ||
            hair.sourceObjectRef().if_contains("receiver") || lock.rows()<2) return {};
    const auto order=ngRigNumbers(get(hair,"draw_order_zsort_path",Array{}));
    const auto shell=ngRigNumbers(get(target,"hair_side_shell",Array{}));
    if (order.empty() || shell.size()<2) return {};
    const auto intoLock=inverse(lock.transform().matrix())*puppet->root->transform().matrix();
    compat::Slice<contracts::Point2> probes;
    for (const auto p : ngRigPoints(get(hair,"draw_order_cloud",Array{})))
        if (toPlane(puppetToRig,{p[0],p[1]})[1]>=socketY) probes.append(p);
    if (probes.empty()) return {};
    const auto alpha=compat::RetainedString::fromStaticLiteral("alpha_runs_128");
    std::vector<double> limits(lock.rows(),-INFINITY);
    std::vector<std::size_t> rows,area(lock.rows()),covered(lock.rows());
    std::vector<bool> hidden(probes.size());
    std::vector<double> support(probes.size(),-INFINITY);
    for (const auto p : probes) {
        const auto y=toPlane(intoLock,{p[0],p[1]})[1];
        std::size_t row=1;
        while (row+1<limits.size() && lock.axisY[row]<y) ++row;
        rows.push_back(row);
        ++area[row];
    }
    Array hosts;
    for (const auto& [id,field] : fields) {
        if (!written.contains(id)) continue;
        std::vector<bool> visible(probes.size());
        bool overlaps=false;
        for (const auto& layer : field.carriers) {
            const auto chart=stringGet(layer.target,"chart","");
            if (layer.rear || (chart!="body" && chart!="neckline" && chart!="topwear_front" &&
                    !chart.starts_with("chest_volume")) || layer.material.sourceObjectRef().if_contains("receiver"))
                continue;
            const auto path=ngRigNumbers(get(layer.material,"draw_order_zsort_path",Array{}));
            const auto n=std::min(path.size(),order.size());
            if (!n) continue;
            const auto diff=std::mismatch(order.begin(),order.begin()+n,path.begin());
            if (diff.first==order.begin()+n) continue;
            compat::Slice<bool> mask;
            if (observation::ngRigAlphaCoverage(layer.material,probes,alpha,&mask)<=0.) continue;
            if (*diff.first>*diff.second) {
                // A higher panel occludes the strand. Its footprint cannot
                // establish a contact with a lower panel behind both.
                for (std::size_t i=0;i<mask.size();++i) hidden[i]=hidden[i] || mask[i];
                continue;
            }
            for (std::size_t i=0;i<mask.size();++i) visible[i]=visible[i] || mask[i];
            hosts.append(indexNative(layer.target,"part"));
            overlaps=true;
        }
        if (!overlaps) continue;
        const auto grid=std::dynamic_pointer_cast<Grid>(gridNode(puppet,id));
        const auto intoGrid=inverse(grid->transform().matrix())*puppet->root->transform().matrix();
        compat::Slice<double> xs,ys;
        for (const auto x : grid->axisX) xs.append(double(x));
        for (const auto y : grid->axisY) ys.append(double(y));
        compat::Slice<contracts::Point2> depths;
        for (const auto& z : written.at(id).second) depths.append(contracts::Point2{ngRigNumber(z),0.});
        for (std::size_t i=0;i<probes.size();++i) {
            if (!visible[i]) continue;
            const XY sample{probes[i][0],probes[i][1]};
            const auto q=toPlane(intoGrid,sample);
            const double z=controls_detail::gridSample(depths,xs,ys,{q[0],q[1]})[0]+shell[1];
            if (std::isfinite(z)) support[i]=std::max(support[i],z);
        }
    }
    if (hosts.empty()) return {};
    for (std::size_t i=0;i<probes.size();++i) {
        if (hidden[i] || !std::isfinite(support[i])) continue;
        // Constrain both ends of the containing interval. The strand is
        // narrow, so its axis must clear even the outer edge of the panel.
        const auto row=rows[i];
        ++covered[row];
        for (const auto j : {row-1,row}) limits[j]=std::max(limits[j],support[i]);
    }
    // An edge grazing the neck does not establish where the lock hangs.
    // At least one section must pass predominantly over the panel. Count
    // each opaque hair sample once even when several garments overlap.
    bool crosses=false;
    for (std::size_t i=1;i<area.size();++i)
        if (covered[i]>area[i]/2) crosses=true;
    if (!crosses) return {};
    Json entry=Object{};
    assignNative(entry,"part",indexNative(target,"part"));
    assignNative(entry,"grid",indexNative(target,"grid"));
    assignNative(entry,"in_front_of",hosts);
    applied.append(entry);
    return limits;
}
}

Json applyFittedBodyDepth(Json state, Json program, Task task, RigTargets& associations) {
    if (stringGet(state,"kind","humanoid")!="humanoid") return state;
    auto bytes = rigSnapshot(task);
    Json report = Object{};
    fit3d::FittedBody fitted;
    fit3d::detail::RestViews restViews;
    try {
        fit3d::detail::RigSources sources{uuid(indexNative(state,"rigRoot")),{},{}};
        constexpr std::string_view prefix = "rig/bone/";
        for (const auto& member : associations.members) {
            const auto tag = member.tag.view();
            if (!tag.starts_with(prefix) || tag == "rig/bone/support") continue;
            const auto& spec = anatomicalSpec(tag.substr(prefix.size()));
            sources.bones.emplace(member.node,static_cast<unsigned>(spec.slot));
        }
        for (const auto& target : indexNative(state,"targets").sourceArrayValue()) {
            const auto owner = stringGet(target,"owner","");
            auto& frame = sources.parts[uuid(indexNative(target,"part"))];
            frame.region = owner.substr(0,owner.find(':'));
            frame.category = stringGet(target,"chart","");
            if (owner.ends_with(":l")) frame.side = 'L';
            if (owner.ends_with(":r")) frame.side = 'R';
        }
        fitted = fit3d::detail::fitRigSnapshot({bytes.data(),bytes.size()},sources,restViews);
    } catch (const std::invalid_argument& error) {
        assignNative(report,"unavailable",core::settings::SettingsString(compat::RetainedString(error.what())));
    }
    ngRigCheckpoint(task);
    std::vector<Surface> surfaces;
    surfaces.reserve(fitted.meshes.size());
    Matrix worldToRig;
    task->runOnMainThread([&] {
        const auto puppet = project::incActivePuppet();
        worldToRig = inverse(puppet->findNodeById(uuid(indexNative(state,"rigRoot")))->transform().matrix());
    });
    Array attachmentSurfaces;
    for (const auto& mesh : fitted.meshes) {
        if (mesh.zone=="head" || mesh.points.empty() || mesh.faces.empty()) continue;
        std::vector<XYZ> points;
        points.reserve(mesh.points.size());
        for (auto p : mesh.points) {
            const auto q = ngTransformHomogeneousPoint(worldToRig,
                {float(p[0]/fitted.frame.scale+fitted.frame.centerX),
                 float(fitted.frame.floor-p[1]/fitted.frame.scale),float(p[2]/fitted.frame.scale)});
            points.push_back({q.x,q.y,q.z});
        }
        const auto metadata = json::ngParseAutoRigJson(compat::RetainedString(mesh.metadata));
        if (const auto attachment=metadata.sourceObjectRef().if_contains("attachment_support")) {
            Json entry=Object{};
            assignNative(entry,"surface",core::settings::SettingsString(compat::RetainedString(mesh.name)));
            assignNative(entry,"support",*attachment);
            attachmentSurfaces.append(entry);
        }
        surfaces.emplace_back(mesh,metadata,std::move(points),surfaces.size());
    }

    std::map<std::uint32_t,Json> materials;
    for (auto material : indexNative(state,"materials").sourceArrayValue())
        materials.emplace(uuid(indexNative(material,"uuid")),material);
    std::map<std::uint32_t,BodyField> fields;
    std::set<std::uint32_t> excluded;
    auto targets = indexNative(state,"targets").sourceArrayValue();
    std::map<std::uint32_t,Json> supportTargets;
    for (const auto& target : targets) {
        const auto part = uuid(indexNative(target,"part")), grid = uuid(indexNative(target,"grid"));
        if (!task->acceptsTarget(part)) excluded.insert(grid);
        if (stringGet(target,"owner","")=="head") continue;
        if (const auto m = materials.find(part); m!=materials.end()) {
            fields[grid].carriers.push_back(carrierFor(target,m->second,surfaces));
            supportTargets.emplace(part,target);
        }
    }
    for (const auto id : excluded) fields.erase(id);
    Matrix puppetToRig;
    task->runOnMainThread([&] {
        puppetToRig = worldToRig*project::incActivePuppet()->root->transform().matrix();
    });
    Array applied,neckSupport,hairContacts;
    Json fittedJoints=Object{};
    Json surfaceParents=Object{};
    const auto initialScale=ngRigNumber(indexNative(program,"native_depth_scale"));
    double scale=initialScale;
    double headOffset=0.;
    const auto contact=ngRigNumbers(get(program,"head_neck_contact",Array{}));
    std::map<std::uint32_t,std::pair<Array,Array>> written;
    std::map<std::uint32_t,Json> gridGeometry;
    auto surfacePairs=get(state,"surface_pairs",Array{}).sourceArrayValue().duplicate();
    Array layeredContacts;
    std::set<std::uint32_t> sharedSourceGrids;
    for (const auto source : get(state,"source_group_grids",Array{}).sourceArrayValue())
        sharedSourceGrids.insert(uuid(indexNative(source,"surface")));
    task->runOnMainThread([&] {
        const auto puppet = project::incActivePuppet();
        const auto root = std::dynamic_pointer_cast<RigRoot>(puppet->findNodeById(uuid(indexNative(state,"rigRoot"))));
        if (!task->targetScope() && !fitted.bodyJoints.empty())
            fittedJoints=registerFittedBodyJoints(program,associations,fitted,worldToRig,root);
        // The painted shoulder overlap can extend under the chest. Use the
        // fitted upper-arm origins, in the same root frame as the weld mesh.
        auto shoulders=get(state,"shoulder_pairs",Array{}).sourceArrayValue().duplicate();
        for (auto& pair : shoulders) {
            if (!get(pair,"matching",false).as_bool() || get(pair,"manual",false).as_bool()) continue;
            const auto side=stringGet(pair,"side","");
            if (side!="L" && side!="R") continue;
            const auto joint=[&](bool left) {
                const auto bone=rigBone(root,associations,left ? "rig/bone/elbow.L" : "rig/bone/elbow.R");
                const auto p=commands::depth::bone::detail::depthBoneNodeRestPosition(root,bone);
                return toRoot(root,p.x,p.y);
            };
            const auto start=joint(side=="L"),other=joint(side!="L");
            const auto dx=start[0]-other[0],dy=start[1]-other[1];
            const auto span=std::hypot(dx,dy);
            if (span>1.e-6) assignNative(pair,"shoulder_plane",array({start[0],start[1],dx/span,dy/span}));
        }
        assignNative(state,"shoulder_pairs",shoulders);
        if (!task->targetScope() && contact.size()==3) {
            // Seat the head model's socket on the final rotation axis in rig space.
            // The neck skin section can be forward of the joint.
            const auto head=rigBone(root,associations,"rig/bone/head_top");
            const auto pivot=commands::depth::bone::detail::depthBoneNodeRestPosition(root,head);
            const auto socket=ngTransformHomogeneousPoint(puppetToRig,
                {float(contact[0]),float(contact[1]),float(contact[2])});
            headOffset=double(pivot.z)-socket.z;
        }
        // A continuation belongs on the same fitted garment as its root,
        // even if its upper pixels overlap another limb in the source image.
        // Preserve composite units and grids with their own source hierarchy.
        bool movedDetails=false;
        if (!task->targetScope()) for (auto& target : targets) {
            const auto part=uuid(indexNative(target,"part"));
            const auto material=materials.find(part);
            if (material==materials.end()) continue;
            const auto ref=material->second.sourceObjectRef().if_contains("garment_support_part");
            if (!ref) continue;
            const auto found=supportTargets.find(uuid(*ref));
            if (found==supportTargets.end()) continue;
            const auto& support=found->second;
            const auto from=uuid(indexNative(target,"grid")),to=uuid(indexNative(support,"grid"));
            if (from==to || !fields.contains(from) || !fields.contains(to) ||
                sharedSourceGrids.contains(from) || sharedSourceGrids.contains(to)) continue;
            const auto node=puppet->findNodeById(part);
            if (!node || node->parentPtr()!=puppet->findNodeById(from)) continue;
            auto& carriers=fields.at(from).carriers;
            const auto entry=std::ranges::find_if(carriers,[&](const Carrier& c) {
                return uuid(indexNative(c.target,"part"))==part;
            });
            if (entry==carriers.end() || carriers.size()==1) continue;
            moveFittedSurfaceUnit(node,puppet->findNodeById(to));
            for (const auto key : {"grid","owner","role","chart","domain"})
                if (const auto value=support.sourceObjectRef().if_contains(key)) assignNative(target,key,*value);
            carriers.erase(entry);
            fields.at(to).carriers.push_back(carrierFor(target,material->second,surfaces));
            movedDetails=true;
        }
        if (movedDetails) {
            puppet->root->build();
            puppet->rescanNodes();
        }
        if (!task->targetScope()) for (auto& [id,field] : fields) bindChestCoverings(field);
        separateFittedSurfaces(fields,puppet,root);
        std::set<std::uint32_t> sharedGarments;
        if (!task->targetScope()) {
            sharedGarments=shareFittedSurfaceGrids(fields,puppet,root,sharedSourceGrids);
            surfaceParents=isolateFittedSurfaceGrids(fields,puppet);
            // A domain can now contain several grids. Follow the planned
            // support Part through splits and merges, preserving the rest frame.
            for (const auto& group:indexNative(indexNative(program,"hierarchy"),"groups").sourceArrayValue()) {
                const auto parent=indexNative(group,"parent");
                const auto* ref=parent.sourceObjectRef().if_contains("grid_part");
                if (!ref) continue;
                const auto support=uuid(*ref);
                const auto origins=indexNative(state,"material_origins");
                const auto origin=puppet->findNodeById(uuid(indexNative(origins,nativeString(indexNative(group,"id")).view())));
                NodeRef matched;
                for (const auto& [id,field]:fields) for (const auto& carrier:field.carriers) {
                    if (uuid(indexNative(carrier.target,"part"))!=support) continue;
                    const auto grid=puppet->findNodeById(id);
                    enforceNative(grid && (!matched || matched==grid),"Ambiguous fitted attachment",__LINE__);
                    matched=grid;
                }
                enforceNative(origin && matched,"Missing fitted attachment support",__LINE__);
                if (origin->parentPtr()!=matched) {
                    moveFittedSurfaceUnit(origin,matched);
                    puppet->root->build();
                    puppet->rescanNodes();
                }
            }
        }
        for (auto& [id,field] : fields) {
            const auto grid = std::dynamic_pointer_cast<Grid>(gridNode(puppet,id));
            enforceNative(bool(grid),"Fitted surface needs a control grid",__LINE__);
            const auto bindingIndex=root->findBindingIndex(id);
            enforceNative(bindingIndex>=0,"Fitted surface needs a bone binding",__LINE__);
            auto& binding=root->bindings[static_cast<std::size_t>(bindingIndex)];
            bool refreshGeometry=std::ranges::any_of(field.carriers,&Carrier::sharesTrunkProjection);
            if (refreshGeometry)
                assignNative(surfaceParents,nativeNumber(id),grid->parentPtr()->getUUID());
            if (!task->targetScope() && !sharedSourceGrids.contains(id)) {
                const auto originalSpan=std::max({1.f,grid->axisX[grid->cols()-1]-grid->axisX[0],
                    grid->axisY[grid->rows()-1]-grid->axisY[0]});
                if (trimGridToArtwork(grid,sharedGarments.contains(id))) {
                    // Preserve the radius floor that the depth evaluator derives
                    // from the span of the original lattice.
                    auto& radius=binding.influenceRule.minimumRadius;
                    radius=std::max(radius,originalSpan*.18f);
                    refreshGeometry=true;
                }
            }
            const auto vertices=grid->getVertices();
            if (refreshGeometry) {
                Array xs,ys;
                for (const auto x : grid->axisX) xs.append(double(x));
                for (const auto y : grid->axisY) ys.append(double(y));
                compat::Slice<contracts::Point2> points;
                for (const auto p : vertices) points.append(toRoot(grid,p.x,p.y));
                Json geometry=Object{};
                assignNative(geometry,"xs",xs);
                assignNative(geometry,"ys",ys);
                assignNative(geometry,"points",ngRigPointsJson(points));
                gridGeometry.emplace(id,std::move(geometry));
            }
        }
        // Finalize the rig-space unit after all axis changes. The head was
        // written before fitting, so convert its samples from the original unit.
        if (!task->targetScope()) {
            std::set<std::uint32_t> ids;
            for (const auto& [id,field]:fields) ids.insert(id);
            for (const auto& target:targets)
                if (stringGet(target,"owner","")=="head") ids.insert(uuid(indexNative(target,"grid")));
            XY lo{INFINITY,INFINITY},hi{-INFINITY,-INFINITY};
            for (const auto id:ids) {
                const auto grid=gridNode(puppet,id);
                const auto transform=worldToRig*grid->transform().matrix();
                const auto vertices=grid->getVertices();
                for (std::size_t i=0;i<vertices.size();++i) {
                    const auto v=vertices.at(i);
                    const auto p=toPlane(transform,{v.x,v.y});
                    for (std::size_t k=0;k<2;++k) {
                        lo[k]=std::min(lo[k],p[k]);
                        hi[k]=std::max(hi[k],p[k]);
                    }
                }
            }
            enforceNative(!ids.empty() && std::isfinite(lo[0]) && std::isfinite(lo[1]),
                "Empty fitted grid bounds",__LINE__);
            const double fittedScale=std::max(1.,std::max(hi[0]-lo[0],hi[1]-lo[1])*.42/2.9);
            if (std::abs(fittedScale-initialScale)>std::max(.001,fittedScale*1e-5)) scale=fittedScale;
        }
        for (auto& [id,field]:fields) {
            const auto grid=std::dynamic_pointer_cast<Grid>(gridNode(puppet,id));
            const auto& binding=root->bindings[static_cast<std::size_t>(root->findBindingIndex(id))];
            const auto setting=binding.sourceSetting(binding.sourceBoneUuids[0]);
            const auto transform=worldToRig*grid->transform().matrix();
            const auto nx=grid->cols();
            const auto vertices=grid->getVertices();
            std::vector<XY> gridPoints;
            std::vector<double> observed;
            for (std::size_t i=0;i<vertices.size();++i) {
                const auto p=vertices.at(i);
                const auto q=toPlane(transform,{p.x,p.y});
                gridPoints.push_back(q);
                observed.push_back(field.direct(q));
            }
            if (!gridPoints.empty() && std::ranges::none_of(observed,[](double z) { return std::isfinite(z); }))
                seedDepthFromArtwork(field,surfaces,puppetToRig,gridPoints,observed);
            auto solved=extendFittedDepth(gridPoints,observed,nx);
            // Sample the same skin for separate collars and for collars
            // painted into a larger panel. Exclude breast relief, trims
            // and the garment's own shell from the contact surface.
            const bool garment=!field.carriers.empty() && std::ranges::all_of(field.carriers,[](const Carrier& carrier) {
                const auto chart=stringGet(carrier.target,"chart","");
                return chart=="neckline" || chart=="topwear_front";
            });
            if (garment || std::ranges::any_of(field.carriers,[](const Carrier& carrier) {
                const auto chart=stringGet(carrier.target,"chart","");
                return chart=="body" || chart.starts_with("chest_volume");
            })) {
                std::vector<double> front(gridPoints.size(),missing);
                for (const auto& surface : surfaces) {
                    if (surface.zone!="torso") continue;
                    for (std::size_t i=0;i<gridPoints.size();++i) {
                        const auto z=surface.depth(gridPoints[i],false);
                        if (std::isfinite(z) && (!std::isfinite(front[i]) || z>front[i])) front[i]=z;
                    }
                }
                const auto envelope=extendFittedDepth(gridPoints,front,nx);
                if (!envelope.empty()) {
                    std::vector<XY> depth;
                    for (const auto z : envelope) depth.push_back({z,0.});
                    smoothFittedGrid(gridPoints,nx,depth);
                    Array samples;
                    for (const auto p : depth) samples.append(p[0]);
                    Json entry=Object{};
                    assignNative(entry,"grid",id);
                    assignNative(entry,"front",samples);
                    assignNative(entry,"garment",garment);
                    neckSupport.append(entry);
                }
            }
            enforceNativeLazy(!solved.empty(),[&] {
                std::string parts;
                for (const auto& carrier : field.carriers) {
                    if (!parts.empty()) parts+=", ";
                    parts+=carrier.name;
                }
                return nativeText({"3D fitting produced no depth for ",grid->getName().view()," (",parts,")"});
            },__LINE__);
            compat::Slice<float> raw;
            Array values, modelDepth;
            for (std::size_t i=0; i<vertices.size(); ++i) {
                const auto value = float(rawDepth(transform,scale,setting.depthScale,setting.depthOffset,
                    vertices.at(i),solved[i]));
                enforceNative(std::isfinite(value),"Fitted body depth is nonfinite",__LINE__);
                raw.append(value);
                values.append(double(value));
                modelDepth.append(solved[i]);
            }
            writeDepths(grid,raw);
            written.emplace(id,std::pair{std::move(values),std::move(modelDepth)});
            applied.append(id);
        }
        if (!task->targetScope())
            appendGarmentAttachments(state,associations,surfacePairs,layeredContacts,fields,puppet,root,puppetToRig,task);
        const bool orientHead=!task->targetScope() && restViews.face.yaw!=0.;
        const bool refitHead=headOffset!=0. || scale!=initialScale || orientHead;
        if (!refitHead && task->targetScope()) return;
        const auto socketY=task->targetScope() ? 0. :
            commands::depth::bone::detail::depthBoneNodeRestPosition(
                root,rigBone(root,associations,"rig/bone/head_top")).y;
        for (const auto& target : targets) {
            if (stringGet(target,"owner","")!="head") continue;
            const auto id=uuid(indexNative(target,"grid"));
            if (written.contains(id)) continue;
            const auto grid=gridNode(puppet,id);
            const auto transform=worldToRig*grid->transform().matrix();
            std::vector<double> clearance;
            const auto part=uuid(indexNative(target,"part"));
            if (!task->targetScope() && materials.contains(part) && !sharedSourceGrids.contains(id)) {
                if (const auto lock=std::dynamic_pointer_cast<Grid>(grid))
                    clearance=sideHairClearance(target,materials.at(part),*lock,fields,written,
                        puppet,puppetToRig,socketY,hairContacts);
            }
            if (!refitHead && clearance.empty()) continue;
            const auto binding=root->bindings[static_cast<std::size_t>(root->findBindingIndex(id))];
            const auto setting=binding.sourceSetting(binding.sourceBoneUuids[0]);
            const auto origin=ngTransformHomogeneousPoint(transform,{0.f,0.f,0.f});
            const auto unit=ngTransformHomogeneousPoint(transform,{0.f,0.f,1.f}).z-origin.z;
            enforceNative(unit!=0. && setting.depthScale!=0.,"Singular head depth frame",__LINE__);
            const auto shift=headOffset/(unit*scale*setting.depthScale);
            auto raw=std::dynamic_pointer_cast<ext::nodes::DepthMappedNode>(grid)->copyDepths();
            Array values, modelDepth;
            const auto vertices=grid->getVertices();
            // Head grids use their own painted depth instead of the body
            // chart. Apply the same rest view in canvas coordinates once,
            // before computing contacts with the already posed clothing.
            if (orientHead) {
                const auto canvas=grid->transform().matrix();
                for (std::size_t i=0;i<raw.size();++i) {
                    const auto p=vertices.at(i);
                    const auto z=(raw[i]*setting.depthScale+setting.depthOffset)*initialScale;
                    const auto q=ngTransformHomogeneousPoint(canvas,{p.x,p.y,float(z)});
                    const auto d=restViews.face.depth({q.x,q.y,q.z});
                    const auto a=ngTransformHomogeneousPoint(worldToRig,q);
                    const auto b=ngTransformHomogeneousPoint(worldToRig,{q.x,q.y,float(d)});
                    raw[i]+=float((b.z-a.z)/(unit*initialScale*setting.depthScale));
                }
            }
            std::size_t cols=0;
            if (!clearance.empty()) {
                const auto lock=std::dynamic_pointer_cast<Grid>(grid);
                cols=lock->cols();
                enforceNative(cols && cols*clearance.size()==raw.size(),"Invalid side hair grid",__LINE__);
                // Interpolate from the original root to the first contact.
                // Across unsupported intervals continue the taut strand,
                // with a free tip below the last contact.
                std::vector<double> baseDepth(clearance.size(),INFINITY);
                for (std::size_t i=0;i<raw.size();++i) {
                    const auto p=vertices.at(i);
                    const auto z=(raw[i]*setting.depthScale+setting.depthOffset)*initialScale;
                    const auto base=ngTransformHomogeneousPoint(transform,{p.x,p.y,float(z)}).z+headOffset;
                    baseDepth[i/cols]=std::min(baseDepth[i/cols],base);
                }
                // Fit the actual depth, not a delta on top of the back of
                // the neck. Otherwise its curvature bends the lock twice.
                // The upper hull is the shortest taut path over the panels.
                const auto y=[&](std::size_t row) { return double(lock->axisY[row]); };
                const auto first=std::find_if(clearance.begin(),clearance.end(),
                    [](double z) { return std::isfinite(z); });
                const auto start=std::size_t(first-clearance.begin());
                for (std::size_t i=0;i<clearance.size();++i)
                    clearance[i]=std::max(baseDepth[i],clearance[i]);
                clearance.back()=*std::max_element(clearance.begin()+start,clearance.end());
                std::vector<std::size_t> hull;
                for (std::size_t i=0;i<clearance.size();++i) {
                    while (hull.size()>=2) {
                        const auto a=hull[hull.size()-2],b=hull.back();
                        if ((clearance[b]-clearance[a])*(y(i)-y(b))>
                                (clearance[i]-clearance[b])*(y(b)-y(a))) break;
                        hull.pop_back();
                    }
                    hull.push_back(i);
                }
                for (std::size_t j=1;j<hull.size();++j) {
                    const auto a=hull[j-1],b=hull[j];
                    if (y(b)<=y(a)) continue;
                    for (auto i=a+1;i<b;++i)
                        clearance[i]=std::lerp(clearance[a],clearance[b],(y(i)-y(a))/(y(b)-y(a)));
                }
                for (std::size_t i=0;i<clearance.size();++i)
                    clearance[i]-=baseDepth[i];
            }
            for (std::size_t i=0;i<raw.size();++i) {
                const double original=raw[i];
                const double normalized=original*setting.depthScale+setting.depthOffset;
                raw[i]=float(original+normalized*(initialScale/scale-1.)/setting.depthScale+shift);
                if (!clearance.empty())
                    raw[i]+=float(clearance[i/cols]/(unit*scale*setting.depthScale));
                enforceNative(std::isfinite(raw[i]),"Head depth is nonfinite",__LINE__);
                values.append(double(raw[i]));
                const auto p=vertices.at(i);
                modelDepth.append(double(ngTransformHomogeneousPoint(transform,{p.x,p.y,
                    float((raw[i]*setting.depthScale+setting.depthOffset)*scale)}).z));
            }
            writeDepths(grid,raw);
            written.emplace(id,std::pair{std::move(values),std::move(modelDepth)});
        }
    });

    Array outlines, unavailable;
    std::map<std::uint32_t,std::uint32_t> gridsByPart;
    std::map<std::uint32_t,std::uint32_t> trunkByGrid;
    std::set<std::uint32_t> trunkContacts;
    std::set<std::uint32_t> neckSkin;
    std::map<std::uint32_t,Json> sectionsByPart;
    std::map<std::uint32_t,Array> frontByPart;
    std::map<std::uint32_t,Array> outlineDrawings,outlineVertices,outlineTriangles;
    std::map<std::uint32_t,std::size_t> panelByPart;
    std::map<std::uint32_t,Array> sheetsByPart;
    // Keep the common grid intact for overlying artwork. At Part resolution
    // an independently drawn lobe owns its relief and its silhouette. The
    // skin behind it must use the rib cage for both the front and the rim.
    std::set<const Surface*> separateChest;
    for (const auto& [grid,field] : fields) for (const auto& layer : field.carriers) {
        if (layer.rear || stringGet(layer.target,"role","")!="bodice" ||
            !stringGet(layer.target,"chart","").starts_with("chest_volume") ||
            layer.material.sourceObjectRef().if_contains("support_part") ||
            get(layer.material,"outline_clip_visible",false).as_bool()) continue;
        for (const auto& surface : surfaces)
            if (surface.zone=="chest" && surface.chestLayers.contains(layer.name))
                separateChest.insert(&surface);
    }
    for (auto& [grid,field] : fields) for (auto& skin : field.carriers) {
        if (!skin.carriesChestRelief || skin.rear) continue;
        const auto separate=[&](const Surface* s) { return separateChest.contains(s); };
        if (std::erase_if(skin.anatomy,separate)) {
            // A shirt assembled from the same artwork may have displaced
            // the anatomical mask during material selection. It is not the
            // support for the body behind a separate chest.
            skin.painted.clear();
        }
    }
    // Sample the actual mesh before welding.
    // A fitted garment keeps its own front, including any cutouts.
    std::set<std::uint32_t> skinFronts;
    std::set<std::uint32_t> chestFronts;
    task->runOnMainThread([&] {
        const auto puppet=project::incActivePuppet();
        puppet->update();
        for (const auto& [grid,field] : fields) for (const auto& carrier : field.carriers) {
            const bool skin=carrier.carriesChestRelief && !carrier.rear;
            const auto* garment=carrier.fittedGarmentFront();
            if (!garment) garment=carrier.garmentRim();
            const bool chest=!carrier.rear && !carrier.painted.empty() &&
                std::ranges::all_of(carrier.painted,[&](const Surface* s) {
                    return separateChest.contains(s) && s->paintedChest.contains(carrier.name);
                });
            if (!skin && !garment && !chest) continue;
            if (skin && (carrier.material.sourceObjectRef().if_contains("support_part") ||
                get(carrier.material,"outline_clip_visible",false).as_bool())) continue;
            const auto id=uuid(indexNative(carrier.target,"part"));
            const auto part=std::dynamic_pointer_cast<nicxlive::core::nodes::Part>(puppet->findNodeById(id));
            if (!part) continue;
            const auto frame=worldToRig*part->meshOverlayMatrix();
            Array samples;
            for (const auto v : part->meshOverlayPoints()) {
                const auto p=toPlane(frame,{v.x,v.y});
                const auto* surface=garment ? garment : carrier.surface(p);
                if (!surface) continue;
                auto z=carrier.depth(*surface,p,false);
                // The panel is sampled more sparsely than the two lobes.
                // Keep its fabric outside the fitted chest at mesh vertices,
                // including between the panel's original sample stations.
                if (garment && garment->conformsToTrunk && std::isfinite(z)) {
                    for (const auto& base : surfaces) if (base.zone=="chest") {
                        const auto front=base.depth(p,false);
                        if (std::isfinite(front)) z=std::max(z,front);
                    }
                }
                if (std::isfinite(z)) {
                    samples.append(p[0]);
                    samples.append(p[1]);
                    samples.append(z);
                }
            }
            if (samples.size()<9) continue;
            frontByPart.emplace(id,std::move(samples));
            if (skin) skinFronts.insert(id);
            if (chest) chestFronts.insert(id);
        }
    });
    Array chestContacts;
    for (const auto& [id,field] : fields) for (const auto& carrier : field.carriers) {
        ngRigCheckpoint(task);
        const auto part=uuid(indexNative(carrier.target,"part"));
        gridsByPart.emplace(part,id);
        if (carrier.carriesChestRelief && !carrier.rear) trunkByGrid.try_emplace(id,part);
        if (const auto clipped=carrier.material.sourceObjectRef().if_contains("outline_clip_visible")) {
            if (clipped->as_bool()) continue;
        } else if (const auto receiver=carrier.material.sourceObjectRef().if_contains("receiver")) {
            const auto source=materials.find(uuid(*receiver));
            if (source!=materials.end() && get(source->second,"active",false).as_bool()) continue;
        }
        const bool neckOnTrunk = !carrier.rear && stringGet(carrier.target,"owner","")=="torso" &&
            stringGet(carrier.target,"role","")=="neck";
        // The anterior volume already shares the fitted rib-cage grid. Copying
        // the arm weld from the skin Part would drag its rim into the armpit.
        const bool relief=stringGet(carrier.target,"chart","").starts_with("chest_volume");
        if ((carrier.sharesTrunkProjection && !relief) || neckOnTrunk) trunkContacts.insert(part);
        if (neckOnTrunk && !carrier.material.sourceObjectRef().if_contains("support_part"))
            neckSkin.insert(part);
        const auto* panel=carrier.garmentRim();
        const bool chest=chestFronts.contains(part);
        // The panel can cross independently rigged lobes. Its grid alone
        // cannot carry their final, per-Part silhouette displacements.
        if (!chestFronts.empty() && !chest && panel && panel->conformsToTrunk &&
            stringGet(carrier.target,"role","")=="bodice" && frontByPart.contains(part)) {
            Json link=Object{};
            Array drivers;
            for (const auto driver : chestFronts) drivers.append(driver);
            assignNative(link,"part",part);
            assignNative(link,"contact_surface",*chestFronts.begin());
            assignNative(link,"chest_drivers",drivers);
            chestContacts.append(link);
        }
        const bool fitRows=skinFronts.contains(part) || chest || panel;
        const auto sections = (!carrier.sharesTrunkProjection || frontByPart.contains(part) || panel) &&
            carrier.material.sourceObjectRef().if_contains("alpha_runs_32") ?
            contourSections(carrier,puppetToRig,materials,task,fitRows ? &outlineDrawings[part] : nullptr,chest)
            : Json(Array{});
        if (fitRows && !outlineDrawings[part].empty()) {
            auto& points=outlineVertices[part];
            auto& triangles=outlineTriangles[part];
            // Keep separate indices for distinct sheets, even when their
            // neutral projections coincide. The neck has its own attachment.
            // Each painted lobe owns its exposed side. Never use the rib
            // cage or the opposite lobe to fill this part's silhouette.
            for (const auto* surface : (panel || chest) ? carrier.painted : carrier.anatomy) {
                if (panel && surface!=panel) continue;
                if (surface->neck || surface->rearFacing) continue;
                if (surface->zone!="chest" && !carrier.painted.empty() &&
                    std::ranges::find(carrier.painted,surface)==carrier.painted.end()) continue;
                const auto first=std::uint32_t(points.size()/3);
                for (const auto& p : surface->cuts.vertices()) for (auto v : p) points.append(v);
                for (const auto& f : surface->cuts.triangles()) for (auto i : f) triangles.append(first+i);
            }
            if (panel && !panel->wrapsTrunk && !triangles.empty()) panelByPart.emplace(part,panel->sheet);
        }
        sectionsByPart.emplace(part,sections);
        if (!carrier.rear) {
            const auto& sheets=carrier.painted.empty() ? carrier.anatomy : carrier.painted;
            for (const auto* surface : sheets) sheetsByPart[part].append(surface->sheet);
        }
    }
    std::set<std::uint32_t> gridsWithContours;
    for (const auto& [part,sections] : sectionsByPart)
        if (!sections.sourceArrayValue().empty()) gridsWithContours.insert(gridsByPart.at(part));
    for (const auto& [part,sections] : sectionsByPart) {
        const auto grid=gridsByPart.at(part);
        const auto trunk=trunkByGrid.find(grid);
        const bool followsTrunk=trunk!=trunkByGrid.end() && trunkContacts.contains(part);
        if (!gridsWithContours.contains(grid) && !followsTrunk && !frontByPart.contains(part) &&
            !outlineTriangles.contains(part)) {
            unavailable.append(part);
            continue;
        }
        Json contour = Object{};
        assignNative(contour,"grid",grid);
        assignNative(contour,"part",part);
        assignNative(contour,"sections",sections);
        assignNative(contour,"sheets",sheetsByPart[part]);
        if (const auto front=frontByPart.find(part);front!=frontByPart.end())
            assignNative(contour,"front_samples",front->second);
        if (skinFronts.contains(part)) assignNative(contour,"skin_front",true);
        if (chestFronts.contains(part)) assignNative(contour,"chest_front",true);
        if (outlineTriangles.contains(part) && !outlineTriangles.at(part).empty()) {
            assignNative(contour,"outline_drawing",outlineDrawings.at(part));
            assignNative(contour,"outline_vertices",outlineVertices.at(part));
            assignNative(contour,"outline_triangles",outlineTriangles.at(part));
            if (panelByPart.contains(part)) assignNative(contour,"panel_sheet",panelByPart.at(part));
        }
        if (followsTrunk) {
            assignNative(contour,"contact_surface",trunk->second);
            // On a fitted panel the grid and front chart already supply the
            // torso motion. Keep the shoulder displacement as a separate term.
            if (frontByPart.contains(part)) assignNative(contour,"fitted_contact",true);
        }
        // The weld stage only admits members of an attachment unit. Attach
        // the actual neck skin to the same shoulder units as its support.
        if (followsTrunk && neckSkin.contains(part)) {
            for (const auto& pair : get(state,"shoulder_pairs",Array{}).sourceArrayValue()) {
                if (!pair.sourceObjectRef().if_contains("shoulder_plane") ||
                    uuid(indexNative(pair,"source"))!=trunk->second) continue;
                const auto arm=uuid(indexNative(pair,"target"));
                const auto unit=framework::Text(std::to_string(uuid(indexNative(state,"rootId")))+
                    "/body/shoulder/"+std::to_string(trunk->second)+"/"+std::to_string(arm));
                associations.members.push_back({"body/shoulder",unit,part});
                assignNative(contour,"neck_skin",true);
            }
        }
        outlines.append(contour);
    }
    for (auto& target : targets) {
        if (const auto match=gridsByPart.find(uuid(indexNative(target,"part"))); match!=gridsByPart.end())
            assignNative(target,"grid",match->second);
        if (const auto it=gridGeometry.find(uuid(indexNative(target,"grid"))); it!=gridGeometry.end())
            for (const auto key : {"xs","ys","points"}) assignNative(target,key,indexNative(it->second,key));
        if (const auto it = written.find(uuid(indexNative(target,"grid"))); it!=written.end()) {
            assignNative(target,"depth",it->second.first);
            assignNative(target,"depth_model_units",it->second.second);
        }
    }
    assignNative(state,"targets",targets);
    assignNative(state,"surface_pairs",surfacePairs);
    // A common grid does not include the panel's later Part-level weld
    // and contour residuals. Sample the finished panel after those passes.
    if (!task->targetScope()) for (const auto& [id,material] : materials) {
        const auto source=stringGet(material,"semantic_source","");
        const bool edge=source=="garment_edge_attachment";
        if (!edge && source!="garment_print_support" && source!="garment_fastening_support" &&
                source!="chest_surface_attachment" &&
                source!="covered_chest_surface") continue;
        const auto host=uuid(indexNative(material,"support_part"));
        if (!gridsByPart.contains(id) || !gridsByPart.contains(host) ||
                (!edge && gridsByPart.at(id)!=gridsByPart.at(host))) continue;
        if (std::ranges::any_of(layeredContacts,[&](const Json& contact) {
            return uuid(indexNative(contact,"part"))==id;
        })) continue;
        Json contact=Object{};
        assignNative(contact,"part",id);
        assignNative(contact,"contact_surface",host);
        if (edge) assignNative(contact,"garment_edge",true);
        if (source=="chest_surface_attachment") assignNative(contact,"surface_attachment",true);
        layeredContacts.append(contact);
    }
    assignNative(state,"fitted_chest_contacts",chestContacts);
    assignNative(state,"fitted_garment_layer_contacts",layeredContacts);
    const auto modelId=framework::Text(std::to_string(uuid(indexNative(state,"rootId"))));
    for (const auto& pair : surfacePairs) {
        if (stringGet(pair,"kind","")!="garment_attachment") continue;
        const auto src=uuid(indexNative(pair,"source")),dst=uuid(indexNative(pair,"target"));
        const auto unit=framework::Text(std::string(modelId.view())+"/garment/attachment/"+
            std::to_string(src)+"/"+std::to_string(dst));
        associations.members.push_back({"garment/attachment",unit,src});
        associations.members.push_back({"garment/attachment",unit,dst});
    }
    assignNative(state,"fitted_body_outlines",outlines);
    assignNative(state,"fitted_body_joints",fittedJoints);
    assignNative(state,"fitted_rest_yaw",array({restViews.body.yaw,restViews.face.yaw}));
    assignNative(state,"fitted_rest_roll",array({restViews.body.roll,restViews.face.roll}));
    assignNative(state,"fitted_surface_parents",surfaceParents);
    assignNative(state,"fitted_neck_support",neckSupport);
    assignNative(state,"head_fitted_depth_offset",headOffset);
    assignNative(state,"fitted_depth_scale",scale);
    assignNative(report,"grids",applied);
    if (!hairContacts.empty()) assignNative(report,"side_hair_in_front_of_torso",hairContacts);
    assignNative(report,"attachment_surfaces",attachmentSurfaces);
    assignNative(report,"contour_parts",outlines.size());
    assignNative(report,"unavailable_contours",unavailable);
    assignNative(state,"fitted_body_depth",report);
    return state;
}

namespace {
enum class GarmentJoin { sleeve, panel, layer };

std::set<std::uint32_t> smoothWeldedGarmentContours(const Json& state,const Array& authored,Task task,
        GarmentJoin stage,Array& log) {
    using Part=nicxlive::core::nodes::Part;
    using Binding=nicxlive::core::param::DeformationParameterBinding;
    using Link=nicxlive::core::nodes::WeldingLink;
    std::set<std::uint32_t> corrected;
    SharedWeldFaces sharedFaces;
    task->runOnMainThread([&] {
        const auto puppet=project::incActivePuppet();
        const auto yawPitch=rigParameter(state,puppet,"Body::Yaw-Pitch"), roll=rigParameter(state,puppet,"Body::Roll");
        if (!yawPitch || !roll) return;
        struct Surface {
            std::shared_ptr<Part> part;
            Matrix restFrame;
            std::vector<XY> rest;
            std::vector<std::array<std::size_t,3>> faces;
            std::vector<std::set<std::size_t>> neighbors;
            std::vector<bool> pinned;
            std::map<std::uint32_t,decltype(Link::indices)> supports;
            std::map<std::uint32_t,std::vector<double>> attachmentWeights;
            std::vector<StretchElement> stretch;
            std::size_t originalFaces{};
            bool dynamic{};
        };
        std::map<std::uint32_t,Surface> surfaces;
        std::vector<std::pair<Link*,decltype(Link::indices)>> links;
        const auto editable=[&](std::uint32_t id) {
            return task->acceptsTarget(id) && std::ranges::none_of(authored,[&](const Json& value) {
                return uuid(value)==id;
            });
        };
        for (const auto& pair : get(state,"surface_pairs",Array{}).sourceArrayValue()) {
            if (stringGet(pair,"kind","")!="garment_attachment" ||
                stringGet(pair,"status","")!="applied_readback_verified" ||
                get(pair,"same_grid_contact",false).as_bool()) continue;
            const auto join=get(pair,"sleeve_join",false).as_bool() ? GarmentJoin::sleeve :
                get(pair,"layer_join",false).as_bool() ? GarmentJoin::layer : GarmentJoin::panel;
            if (join!=stage) continue;
            const auto id=uuid(indexNative(pair,"source")), peer=uuid(indexNative(pair,"target"));
            if (!editable(id)) continue;
            const auto part=std::dynamic_pointer_cast<Part>(puppet->findNodeById(id));
            const auto support=std::dynamic_pointer_cast<Part>(puppet->findNodeById(peer));
            if (!part || !support) continue;
            const auto link=std::ranges::find_if(part->weldedLinks,[&](const auto& l) {
                return l.targetUUID==peer && l.weight==0.f;
            });
            const auto reverse=std::ranges::find_if(support->weldedLinks,[&](const auto& l) {
                return l.targetUUID==id && l.weight==1.f;
            });
            if (link==part->weldedLinks.end() || reverse==support->weldedLinks.end()) continue;
            if (std::ranges::any_of(links,[&](const auto& saved) { return saved.first==&*link; })) continue;
            auto& receiving=surfaces[id];
            receiving.part=part;
            receiving.supports.emplace(peer,link->indices);
            surfaces[peer].part=support;
            if (editable(peer)) appendWeldFaces(sharedFaces,peer,*part,*link);
            links.emplace_back(&*link,link->indices);
            links.emplace_back(&*reverse,reverse->indices);
        }
        if (surfaces.empty()) return;
        const auto read=[](const auto& part) {
            const auto frame=part->meshOverlayMatrix();
            std::vector<XY> points;
            for (const auto p : part->meshOverlayPoints()) points.push_back(toPlane(frame,{p.x,p.y}));
            return points;
        };
        yawPitch->value=yawPitch->defaults;
        roll->value=roll->defaults;
        puppet->update();
        for (auto& [id,layer] : surfaces) {
            layer.restFrame=layer.part->meshOverlayMatrix();
            layer.rest=read(layer.part);
            layer.neighbors.resize(layer.rest.size());
            layer.pinned.resize(layer.rest.size());
            for (const auto& link : layer.part->weldedLinks) if (link.weight<1.f)
                for (std::size_t i=0;i<layer.rest.size() && i<link.indices.size();++i)
                    layer.pinned[i]=layer.pinned[i] || link.indices[i]>=0;
            auto indices=layer.part->getMesh().indices;
            for (std::size_t i=0;i+2<indices.size();i+=3) {
                const auto face=layer.faces.emplace_back(std::array<std::size_t,3>{indices[i],indices[i+1],indices[i+2]});
                for (std::size_t k=0;k<3;++k) {
                    const auto a=face[k],b=face[(k+1)%3];
                    layer.neighbors[a].insert(b);
                    layer.neighbors[b].insert(a);
                }
            }
            layer.originalFaces=layer.faces.size();
            if (stage==GarmentJoin::sleeve && !layer.supports.empty()) for (const auto& face : layer.faces) {
                const auto [a,b,c]=face;
                if (layer.pinned[a] && layer.pinned[b] && layer.pinned[c]) continue;
                const auto u=add(layer.rest[b],layer.rest[a],-1.);
                const auto v=add(layer.rest[c],layer.rest[a],-1.);
                const auto det=u[0]*v[1]-u[1]*v[0];
                if (std::abs(det)<=1.e-6) continue;
                layer.stretch.push_back({face,{v[1]/det,-v[0]/det},{-u[1]/det,u[0]/det}});
            }
            if (const auto found=sharedFaces.find(id);found!=sharedFaces.end())
                layer.faces.insert(layer.faces.end(),found->second.begin(),found->second.end());
            for (const auto& [peer,paired] : layer.supports) {
                double span=0.;
                for (std::size_t i=0;i<paired.size();++i) if (paired[i]>=0)
                    for (const auto j : layer.neighbors[i]) if (paired[j]<0)
                        span=std::max(span,distance(layer.rest[i],layer.rest[j]));
                if (span<=0.) continue;
                auto& weights=layer.attachmentWeights[peer];
                weights.resize(layer.rest.size());
                for (std::size_t i=0;i<layer.rest.size();++i) if (!layer.pinned[i]) {
                    double nearest=std::numeric_limits<double>::infinity();
                    for (std::size_t j=0;j<paired.size();++j) if (paired[j]>=0)
                        nearest=std::min(nearest,distance(layer.rest[i],layer.rest[j]));
                    weights[i]=jointFade(1.-nearest/(2.*span));
                }
            }
            for (auto node=layer.part->parentPtr();node;node=node->parentPtr())
                if (const auto grid=std::dynamic_pointer_cast<Grid>(node)) layer.dynamic|=grid->dynamic;
        }
        for (const auto& parameter : {yawPitch,roll}) {
            const auto neutral=parameter->findClosestKeypoint(parameter->defaults);
            const auto nx=parameter->axisPoints[0].size(),ny=parameter->axisPoints[1].size();
            std::map<std::uint32_t,std::vector<compat::Slice<float>>> keys;
            for (unsigned x=0;x<nx;++x) for (unsigned y=0;y<ny;++y) {
                if (x==neutral.x && y==neutral.y) continue;
                ngRigCheckpoint(task);
                parameter->value=parameter->unmapValue({parameter->axisPoints[0][x],parameter->axisPoints[1][y]});
                std::map<std::uint32_t,std::vector<XY>> free;
                // Sample the inherited pose before the exact joins are applied.
                compat::ngRunWithScopeExit([&] {
                    for (auto& [link,values] : links) link->indices={};
                    puppet->update();
                    for (const auto& [id,layer] : surfaces) free.emplace(id,read(layer.part));
                },[&] { for (auto& [link,values] : links) link->indices=values; });
                puppet->update();
                std::map<std::uint32_t,std::vector<XY>> projected, supports;
                for (const auto& [id,layer] : surfaces) {
                    projected.emplace(id,read(layer.part));
                    if (layer.supports.empty()) {
                        auto pose=projected.at(id);
                        // Fully joined receiver triangles deform with the
                        // supporting mesh even where its edges differ.
                        if (sharedFaces.contains(id)) repairProjectedPart(layer.rest,layer.faces,layer.pinned,pose);
                        supports.emplace(id,std::move(pose));
                    }
                }
                for (const auto& [id,layer] : surfaces) {
                    const auto& posed=projected.at(id);
                    const auto& unjoined=free.at(id);
                    auto target=layer.supports.empty() ? supports.at(id) : posed;
                    if (!layer.supports.empty()) {
                        for (const auto& [peer,indices] : layer.supports) {
                            const auto found=supports.find(peer);
                            if (found==supports.end()) continue;
                            for (std::size_t i=0;i<indices.size();++i)
                                if (indices[i]>=0) target[i]=found->second[indices[i]];
                        }
                        std::vector<XY> displacement(posed.size());
                        for (std::size_t i=0;i<posed.size();++i) if (layer.pinned[i])
                            displacement[i]=add(target[i],unjoined[i],-1.);
                        // Continue the anchor displacement through free triangles.
                        for (unsigned sweep=0;sweep<128;++sweep) {
                            double largest=0.;
                            for (std::size_t i=0;i<posed.size();++i) {
                                const auto& neighbors=layer.neighbors[i];
                                if (layer.pinned[i] || neighbors.empty()) continue;
                                XY next{};
                                for (const auto j : neighbors) next=add(next,displacement[j],1./neighbors.size());
                                largest=std::max(largest,distance(next,displacement[i]));
                                displacement[i]=next;
                            }
                            if (largest<1.e-4) break;
                        }
                        for (std::size_t i=0;i<target.size();++i) if (!layer.pinned[i]) {
                            const auto p=layer.rest[i];
                            const auto base=add(unjoined[i],displacement[i]);
                            XY motion{};
                            double weight=0.;
                            for (const auto& [peer,weights] : layer.attachmentWeights) {
                                if (weights[i]<=0. || !supports.contains(peer)) continue;
                                const auto& frame=surfaces.at(peer);
                                const auto posedPoint=inheritedContourPoint({p[0],p[1]},frame.rest,supports.at(peer),
                                    std::span(frame.faces).first(frame.originalFaces));
                                motion=add(motion,add({posedPoint[0],posedPoint[1]},base,-1.),weights[i]);
                                weight+=weights[i];
                            }
                            target[i]=add(base,motion,1./std::max(1.,weight));
                            // Limit the jacket residual to the transition band
                            // around the armhole. The rest follows its torso grid.
                            if (stage==GarmentJoin::sleeve)
                                target[i]=add(posed[i],add(target[i],posed[i],-1.),std::min(1.,weight));
                        }
                        // A weld can reintroduce strain after the grid solve.
                        if (!layer.stretch.empty()) {
                            for (std::size_t i=0;i<target.size();++i)
                                displacement[i]=add(target[i],layer.rest[i],-1.);
                            relaxSurfaceStretch(layer.stretch,layer.pinned,displacement);
                            for (std::size_t i=0;i<target.size();++i) if (!layer.pinned[i])
                                target[i]=add(layer.rest[i],displacement[i]);
                        }
                        repairProjectedPart(layer.rest,layer.faces,layer.pinned,target);
                        for (std::size_t i=0;i<target.size();++i) if (layer.pinned[i]) target[i]=posed[i];
                    }
                    if (std::ranges::equal(target,posed)) continue;
                    const auto current=std::dynamic_pointer_cast<Binding>(parameter->getBinding(layer.part,"deform"));
                    const auto previous=current ? current->getValue({x,y}).vertexOffsets : nicxlive::core::math::Vec2Array{};
                    const auto toLocal=inverse(layer.dynamic ? layer.restFrame : layer.part->meshOverlayMatrix());
                    const auto origin=toPlane(toLocal,{});
                    auto& result=keys.try_emplace(id,nx*ny).first->second[x*ny+y];
                    for (std::size_t i=0;i<target.size();++i) {
                        const auto delta=controls_detail::projectedContourResidual(
                            {layer.rest[i][0],layer.rest[i][1]},{posed[i][0],posed[i][1]},{target[i][0],target[i][1]},
                            layer.dynamic,[&](contracts::Point2 p) {
                                return inheritedContourPoint(p,layer.rest,posed,layer.faces);
                            });
                        const auto local=add(toPlane(toLocal,{delta[0],delta[1]}),origin,-1.);
                        const auto prior=i<previous.size() ? previous.at(i) : nicxlive::core::math::Vec2{};
                        result.append(float(prior.x+local[0]));
                        result.append(float(prior.y+local[1]));
                    }
                }
            }
            parameter->value=parameter->defaults;
            puppet->update();
            for (const auto& [id,poses] : keys) {
                const auto& layer=surfaces.at(id);
                const auto context=editorContext({layer.part});
                context->parameters({parameter});context->hasExplicitKeyPoint(true);
                const auto binding=parameter->getBinding(layer.part,"deform");
                const compat::Slice<float> zero(std::vector<float>(layer.rest.size()*2));
                for (unsigned x=0;x<nx;++x) for (unsigned y=0;y<ny;++y) {
                    const auto& offsets=poses[x*ny+y];
                    if (offsets.empty() && binding && binding->isSet({x,y})) continue;
                    context->keyPoint({x,y});
                    const auto result=commandSource([&] {
                        return createNativeObject<commands::model::set_deform_binding::SetDeformBindingCommand>(
                            compat::RetainedString::fromStaticLiteral("deform"),offsets.empty() ? zero : offsets,true,false);
                    },[&] { return context; });
                    enforceNativeLazy(result->succeeded,[&] { return result->message; },__LINE__);
                }
                recordPartOperation(log,id,stage==GarmentJoin::sleeve ? "sleeve_seam" :
                    stage==GarmentJoin::panel ? "panel_seam" : "layer_seam",parameter->getUUID());
                if (!layer.supports.empty()) corrected.insert(id);
            }
        }
        puppet->update();
    });
    std::set<std::uint32_t> supports;
    for (const auto& [id,faces] : sharedFaces) supports.insert(id);
    repairWeldedBodyRoll(state,task,log,&supports,&sharedFaces);
    return corrected;
}

std::set<std::uint32_t> alignFittedTrunkContacts(const Json& state,const Array& outlines,
        const Array& authored,Task task,Array& log,const char* rule,const ShoulderTransitions* shoulders=nullptr,
        bool chestCovers=false,std::set<std::uint32_t>* coupledCovers=nullptr) {
    if (std::ranges::none_of(outlines,[](const Json& item) {
            return item.sourceObjectRef().if_contains("contact_surface")!=nullptr;
        })) return {};
    using Part=nicxlive::core::nodes::Part;
    using Binding=nicxlive::core::param::DeformationParameterBinding;
    struct Pose { Matrix frame; std::vector<XY> points; };
    const auto read=[](const std::shared_ptr<Part>& part) {
        Pose result{part->meshOverlayMatrix(),{}};
        for (const auto p : part->meshOverlayPoints())
            result.points.push_back(toPlane(result.frame,{p.x,p.y}));
        return result;
    };
    using Face=std::array<std::size_t,3>;
    const auto facesOf=[](const std::shared_ptr<Part>& part) {
        const auto& indices=part->getMesh().indices;
        std::vector<Face> faces;
        for (std::size_t i=0;i+2<indices.size();i+=3) faces.push_back({indices[i],indices[i+1],indices[i+2]});
        return faces;
    };
    struct Sample { Face triangle; std::array<double,3> weights; XY extrapolation; double gain; };
    struct Layer {
        std::shared_ptr<Part> part,body;
        Pose rest;
        std::vector<Face> faces;
        std::vector<std::optional<Sample>> contacts;
        std::vector<bool> pinned;
        bool dynamic,authoredYawPitch,coherent;
        shell::WeldTransition extension;
        std::vector<std::pair<std::size_t,std::size_t>> junction;
        double reach{};
        std::size_t fittedAnchors{};
        std::vector<std::shared_ptr<Part>> supports;
        std::vector<double> influence;
        bool edgeAttachment{};
        bool surfaceAttachment{};
        std::vector<bool> motionPins;
        bool edgeOnCover{};
    };
    std::set<std::uint32_t> rollParts;
    task->runOnMainThread([&] {
        const auto puppet=project::incActivePuppet();
        const auto yawPitch=rigParameter(state,puppet,"Body::Yaw-Pitch");
        const auto roll=rigParameter(state,puppet,"Body::Roll");
        if (!yawPitch || !roll) return;
        yawPitch->value=yawPitch->defaults;
        roll->value=roll->defaults;
        puppet->update();
        std::vector<Layer> layers;
        for (const auto& outline : outlines) {
            const auto* parent=outline.sourceObjectRef().if_contains("contact_surface");
            if (!parent) continue;
            if (shoulders && !shoulders->patches.contains(uuid(*parent))) continue;
            ngRigCheckpoint(task);
            const auto id=uuid(indexNative(outline,"part"));
            if (!task->acceptsTarget(id)) continue;
            const auto part=std::dynamic_pointer_cast<Part>(puppet->findNodeById(id));
            const auto body=std::dynamic_pointer_cast<Part>(puppet->findNodeById(uuid(*parent)));
            if (!body || !part) continue;
            const auto rest=read(part);
            auto surface=read(body);
            auto surfaceFaces=facesOf(body);
            const auto painted=ngRigNumbers(get(outline,"painted_contact",Array{}));
            const auto toRoot=inverse(puppet->root->transform().matrix());
            // Form a disjoint union in neutral coordinates. A triangle is
            // always owned by just one host, including at the centre gap.
            std::vector<std::shared_ptr<Part>> supports;
            std::vector<std::pair<std::size_t,compat::Slice<bool>>> masks;
            if (const auto* drivers=outline.sourceObjectRef().if_contains("chest_drivers")) {
                compat::Slice<contracts::Point2> probes;
                for (const auto p : rest.points) {
                    const auto q=toPlane(toRoot,p);
                    probes.append(contracts::Point2{q[0],q[1]});
                }
                surface.points.clear();
                surfaceFaces.clear();
                for (const auto& driver : drivers->sourceArrayValue()) {
                    const auto host=std::dynamic_pointer_cast<Part>(puppet->findNodeById(uuid(driver)));
                    if (!host || host==part) continue;
                    compat::Slice<bool> covered;
                    for (const auto& material : get(state,"materials",Array{}).sourceArrayValue()) {
                        if (uuid(indexNative(material,"uuid"))!=host->getUUID()) continue;
                        observation::ngRigAlphaCoverage(material,probes,
                            compat::RetainedString::fromStaticLiteral("alpha_runs_32"),&covered);
                        break;
                    }
                    if (covered.size()!=probes.size() || std::ranges::none_of(covered,[](bool v){return v;}))
                        continue;
                    const auto pose=read(host);
                    for (auto f : facesOf(host)) {
                        for (auto& v : f) v+=surface.points.size();
                        surfaceFaces.push_back(f);
                    }
                    surface.points.insert(surface.points.end(),pose.points.begin(),pose.points.end());
                    masks.emplace_back(surface.points.size(),covered);
                    supports.push_back(host);
                }
                if (supports.empty()) continue;
            }
            const bool fitted=shoulders && get(outline,"fitted_contact",false).as_bool();
            compat::Slice<bool> fabric;
            if (fitted) {
                // A panel with its own front surface is attached at the armhole,
                // not everywhere the skin's weld transition has spread.
                std::vector<bool> seam(surface.points.size());
                const auto drivers=shoulders->drivers.find(body->getUUID());
                if (drivers==shoulders->drivers.end()) continue;
                for (const auto& link : body->weldedLinks) {
                    if (link.weight!=0.f || !drivers->second.contains(link.targetUUID)) continue;
                    for (std::size_t i=0;i<seam.size() && i<link.indices.size();++i)
                        if (link.indices[i]>=0) seam[i]=true;
                }
                std::erase_if(surfaceFaces,[&](const auto& face) {
                    return !shell::weldedFace(face,seam);
                });
                if (surfaceFaces.empty()) continue;
                compat::Slice<contracts::Point2> probes;
                for (const auto p : rest.points) {
                    const auto q=toPlane(toRoot,p);
                    probes.append(contracts::Point2{q[0],q[1]});
                }
                for (const auto& material : get(state,"materials",Array{}).sourceArrayValue()) {
                    if (uuid(indexNative(material,"uuid"))!=id) continue;
                    observation::ngRigAlphaCoverage(material,probes,
                        compat::RetainedString::fromStaticLiteral("alpha_runs_32"),&fabric);
                    break;
                }
            }
            auto& layer=layers.emplace_back(Layer{part,body,rest,facesOf(part),
                std::vector<std::optional<Sample>>(rest.points.size()),
                std::vector<bool>(rest.points.size()),false,
                (!shoulders && get(outline,"fitted_contact",false).as_bool()) ||
                    std::ranges::any_of(authored,[&](const Json& value) { return uuid(value)==id; }),
                get(outline,"coherent_attachment",false).as_bool(),{},{},0.,0,std::move(supports),{}});
            layer.edgeAttachment=get(outline,"garment_edge",false).as_bool();
            layer.surfaceAttachment=get(outline,"surface_attachment",false).as_bool();
            layer.edgeOnCover=layer.edgeAttachment && coupledCovers && coupledCovers->contains(body->getUUID());
            if (const auto* points=outline.sourceObjectRef().if_contains("neck_contact_pairs")) {
                const auto ids=ngRigNumbers(*points);
                for (std::size_t i=0;i+1<ids.size();i+=2)
                    layer.junction.emplace_back(std::size_t(ids[i]),std::size_t(ids[i+1]));
            }
            for (auto node=part->parentPtr();node;node=node->parentPtr())
                if (const auto grid=std::dynamic_pointer_cast<Grid>(node)) layer.dynamic|=grid->dynamic;
            for (const auto& link : part->weldedLinks)
                for (std::size_t i=0;i<layer.pinned.size() && i<link.indices.size();++i)
                    layer.pinned[i]=layer.pinned[i] || link.indices[i]>=0;
            std::vector<double> localSpan(rest.points.size());
            if (fitted || painted.size()==4 || !layer.supports.empty()) {
                for (const auto& face : layer.faces) for (std::size_t k=0;k<3;++k) {
                    const auto a=face[k],b=face[(k+1)%3];
                    const auto edge=distance(rest.points[a],rest.points[b]);
                    localSpan[a]=std::max(localSpan[a],edge);
                    localSpan[b]=std::max(localSpan[b],edge);
                }
            }
            for (std::size_t i=0;i<rest.points.size();++i) {
                if (layer.pinned[i] || (i<fabric.size() && !fabric[i])) continue;
                const auto p=rest.points[i];
                double paintGain=1.;
                if (painted.size()==4) {
                    if (localSpan[i]<=0.) continue;
                    const auto q=toPlane(toRoot,p);
                    const auto dx=std::max({painted[0]-q[0],q[0]-painted[2],0.});
                    const auto dy=std::max({painted[1]-q[1],q[1]-painted[3],0.});
                    paintGain=jointFade(1.-std::hypot(dx,dy)/localSpan[i]);
                    if (paintGain==0.) continue;
                }
                double closest=std::numeric_limits<double>::infinity();
                for (const auto face : surfaceFaces) {
                    if (!masks.empty()) {
                        const auto host=std::ranges::find_if(masks,[&](const auto& m){return face[0]<m.first;});
                        if (host==masks.end() || !host->second[i]) continue;
                    }
                    const auto a=surface.points[face[0]], b=surface.points[face[1]], c=surface.points[face[2]];
                    const auto u=add(b,a,-1.),v=add(c,a,-1.);
                    if (std::abs(u[0]*v[1]-u[1]*v[0])<=1.e-8) continue;
                    const auto weights=geometry::ngRigClosestTriangleWeights({p[0],p[1]},
                        {a[0],a[1]},{b[0],b[1]},{c[0],c[1]});
                    const auto nearest=add(add(add({},a,weights[0]),b,weights[1]),c,weights[2]);
                    const auto separation=distance(nearest,p);
                    if (separation>=closest) continue;
                    if (separation<=1.e-4) {
                        layer.contacts[i]=Sample{face,{weights[0],weights[1],weights[2]},XY{},paintGain};
                        break;
                    }
                    closest=separation;
                    // Continue the donor's motion just past the contact so
                    // its boundary does not kink into the free surface.
                    const auto span=2.*std::max({distance(a,b),distance(b,c),distance(c,a)});
                    layer.contacts[i]=Sample{face,{weights[0],weights[1],weights[2]},add(p,nearest,-1.),
                        paintGain*jointFade(1.-separation/std::max(span,2.*localSpan[i]))};
                }
            }
            if (shoulders || !layer.junction.empty() || !layer.supports.empty() ||
                    layer.edgeAttachment || layer.surfaceAttachment) {
                // Only points inside the supporting triangles transfer motion.
                // Continue the displacement over the receiving mesh. Using
                // each nearest triangle's size to extrapolate would introduce
                // a discontinuity at the edge of a finely sampled shoulder.
                auto fixed=layer.pinned;
                std::vector<bool> inside(fixed.size());
                XY lo{INFINITY,INFINITY},hi{-INFINITY,-INFINITY};
                for (const auto& [i,j] : layer.junction) {
                    enforceNative(i<fixed.size() && j<surface.points.size() &&
                        distance(rest.points[i],surface.points[j])<.004,"Invalid neck contact sample",__LINE__);
                    layer.contacts[i]=Sample{{j,j,j},{1.,0.,0.},XY{},1.};
                }
                for (std::size_t i=0;i<fixed.size();++i) {
                    if (layer.contacts[i] && layer.contacts[i]->extrapolation==XY{})
                        inside[i]=fixed[i]=true;
                    else layer.contacts[i].reset();
                    if (!shoulders && !inside[i]) continue;
                    for (unsigned d=0;d<2;++d) {
                        lo[d]=std::min(lo[d],rest.points[i][d]);
                        hi[d]=std::max(hi[d],rest.points[i][d]);
                    }
                }
                layer.reach=shoulders ? distance(lo,hi) : std::min(hi[0]-lo[0],hi[1]-lo[1]);
                if (!layer.supports.empty()) {
                    layer.reach=0.;
                    for (std::size_t i=0;i<inside.size();++i) if (inside[i]) {
                        ++layer.fittedAnchors;
                        layer.reach=std::max(layer.reach,2.*localSpan[i]);
                    }
                    if (!layer.fittedAnchors) {
                        layers.pop_back();
                        continue;
                    }
                }
                if (fitted) {
                    // Continue the seam displacement over the connected cloth.
                    // Use one support for all keys so the falloff never jumps
                    // between poses. Leave the remaining front and side intact.
                    layer.reach=0.;
                    for (std::size_t i=0;i<inside.size();++i) if (inside[i]) {
                        ++layer.fittedAnchors;
                        layer.reach=std::max(layer.reach,localSpan[i]);
                        for (const auto& [key,motion] : shoulders->motions) {
                            if (std::get<0>(key)!=body->getUUID()) continue;
                            for (const auto v : layer.contacts[i]->triangle)
                                layer.reach=std::max(layer.reach,distance({},motion[v]));
                        }
                    }
                    layer.reach*=2.;
                }
                if (layer.edgeAttachment || layer.surfaceAttachment) {
                    layer.fittedAnchors=std::ranges::count(inside,true);
                    if (!layer.fittedAnchors) {
                        layers.pop_back();
                        continue;
                    }
                    layer.motionPins=shell::motionPins(layer.faces,layer.pinned,inside);
                    layer.reach=distance(lo,hi);
                }
                layer.extension=shell::WeldTransition(rest.points,layer.faces,fixed,inside,layer.reach);
                if (!layer.supports.empty()) {
                    layer.influence=layer.extension.influence(rest.points.size());
                    layer.motionPins=shell::motionPins(layer.faces,layer.pinned,inside);
                    for (std::size_t i=0;i<layer.pinned.size();++i)
                        if (layer.influence[i]==0.) layer.pinned[i]=true;
                }
                for (const auto& [i,j] : layer.junction) layer.pinned[i]=true;
            }
        }
        if (layers.empty()) return;
        for (const auto& parameter : {yawPitch,roll}) {
            if (chestCovers && parameter!=yawPitch) continue;
            const auto neutral=parameter->findClosestKeypoint(parameter->defaults);
            const auto nx=parameter->axisPoints[0].size(),ny=parameter->axisPoints[1].size();
            std::set<std::uint32_t> locked;
            struct ContactKeys {
                std::vector<Pose> inherited;
                std::vector<std::vector<XY>> projected;
                std::vector<std::vector<XY>> reference;
            };
            std::map<std::uint32_t,ContactKeys> keys;
            for (const auto& layer : layers)
                if (parameter==yawPitch ? layer.authoredYawPitch : bool(parameter->getBinding(layer.part,"deform")))
                    locked.insert(layer.part->getUUID());
            for (unsigned x=0;x<nx;++x) for (unsigned y=0;y<ny;++y) {
                if (x==neutral.x && y==neutral.y) continue;
                ngRigCheckpoint(task);
                parameter->value=parameter->unmapValue({parameter->axisPoints[0][x],parameter->axisPoints[1][y]});
                puppet->update();
                std::map<std::uint32_t,Pose> bodies;
                for (const auto& layer : layers) {
                    if (locked.contains(layer.part->getUUID())) continue;
                    if (!layer.supports.empty() && parameter!=yawPitch) continue;
                    const auto id=layer.body->getUUID();
                    auto& poses=keys[layer.part->getUUID()];
                    if (poses.inherited.empty()) {
                        poses.inherited.resize(nx*ny);
                        poses.projected.resize(nx*ny);
                        poses.projected[neutral.x*ny+neutral.y]=layer.rest.points;
                        if (chestCovers || (layer.edgeOnCover && parameter==yawPitch)) {
                            poses.reference.resize(nx*ny);
                            poses.reference[neutral.x*ny+neutral.y]=layer.rest.points;
                        }
                    }
                    auto& posed=poses.inherited[x*ny+y];
                    posed=read(layer.part);
                    auto& target=poses.projected[x*ny+y];
                    target=posed.points;
                    // Only the neutral key is immutable. At zero yaw the
                    // carrier still has to follow the pitched support.
                    const std::vector<XY>* motion=nullptr;
                    std::vector<XY> support;
                    if (shoulders) {
                        const auto key=ShoulderTransitions::MotionKey{id,parameter->getUUID(),x,y};
                        const auto found=shoulders->motions.find(key);
                        if (found==shoulders->motions.end()) continue;
                        motion=&found->second;
                    } else if (!layer.supports.empty()) {
                        for (const auto& host : layer.supports) {
                            const auto key=host->getUUID();
                            if (!bodies.contains(key)) bodies.emplace(key,read(host));
                            const auto& points=bodies.at(key).points;
                            support.insert(support.end(),points.begin(),points.end());
                        }
                    } else if (!bodies.contains(id)) bodies.emplace(id,read(layer.body));
                    const auto& body=motion ? *motion : !support.empty() ? support : bodies.at(id).points;
                    std::vector<std::pair<std::size_t,XY>> anchors;
                    for (std::size_t i=0;i<target.size();++i) if (const auto& sample=layer.contacts[i]) {
                        auto surface=sample->extrapolation;
                        for (std::size_t k=0;k<3;++k)
                            surface=add(surface,body[sample->triangle[k]],sample->weights[k]);
                        target[i]=motion ? add(target[i],surface) :
                            add(target[i],add(surface,target[i],-1.),sample->gain);
                        if (layer.coherent && sample->gain==1. && sample->extrapolation==XY{})
                            anchors.emplace_back(i,surface);
                    }
                    if (layer.edgeAttachment) {
                        if (!poses.reference.empty()) poses.reference[x*ny+y]=target;
                        layer.extension.carryEdge(posed.points,layer.motionPins,target);
                    } else if (!layer.supports.empty()) {
                        if (!layer.extension.follow(layer.rest.points,posed.points,layer.influence,target)) {
                            target=posed.points;
                            poses.reference[x*ny+y]=target;
                            continue;
                        }
                        // The bounded field is a safe starting point. Its
                        // gradient limit alone can reject a valid expansion
                        // of the supporting surface on the exposed side.
                        const auto contact=target;
                        poses.reference[x*ny+y]=contact;
                        shell::smoothFit(posed.points,layer.faces,layer.pinned,target);
                        shell::constrain(posed.points,layer.faces,layer.pinned,target);
                        shell::relaxWeldFront(layer.rest.points,layer.faces,layer.pinned,contact,target);
                    } else if ((motion || !layer.junction.empty() || layer.surfaceAttachment) &&
                            !layer.extension.apply(posed.points,target,true)) {
                        target=posed.points;
                        continue;
                    }
                    if (!anchors.empty()) {
                        XY center{}, projected{};
                        for (const auto& [i,p] : anchors) {
                            center=add(center,layer.rest.points[i],1./anchors.size());
                            projected=add(projected,p,1./anchors.size());
                        }
                        double along=0., across=0.;
                        for (const auto& [i,p] : anchors) {
                            const auto a=add(layer.rest.points[i],center,-1.),b=add(p,projected,-1.);
                            along+=dot(a,b);
                            across+=a[0]*b[1]-a[1]*b[0];
                        }
                        // Stitch and buckle details take one in-plane motion
                        // from the sleeve instead of stretching point by point.
                        const auto angle=std::atan2(across,along);
                        const auto c=std::cos(angle),s=std::sin(angle);
                        for (std::size_t i=0;i<target.size();++i) if (!layer.pinned[i]) {
                            const auto q=add(layer.rest.points[i],center,-1.);
                            target[i]=add(projected,{c*q[0]-s*q[1],s*q[0]+c*q[1]});
                        }
                    }
                    repairProjectedPart(layer.rest.points,layer.faces,layer.pinned,target);
                }
            }
            parameter->value=parameter->defaults;
            puppet->update();
            for (const auto& layer : layers) {
                const auto found=keys.find(layer.part->getUUID());
                if (found==keys.end()) continue;
                auto& poses=found->second;
                const auto center=unsigned(neutral.x*ny+neutral.y);
                poses.inherited[center]=layer.rest;
                if (!chestCovers && std::ranges::equal(poses.projected,poses.inherited,
                        {},std::identity{},&Pose::points)) continue;
                // Repair contact on its own mesh before those positions
                // become boundary data for the angular fit.
                if ((shoulders || !layer.junction.empty() || !layer.supports.empty() || layer.edgeAttachment) &&
                    parameter==yawPitch && !layer.dynamic)
                    shell::protectInterpolation(layer.rest.points,layer.faces,layer.pinned,
                        unsigned(nx),unsigned(ny),center,poses.projected,
                        [&](unsigned k,std::size_t i) { return poses.inherited[k].points[i]; },
                        !layer.junction.empty() || !layer.supports.empty() || layer.edgeAttachment);
                if (chestCovers && !layer.dynamic && !layer.supports.empty()) {
                    // The contact solve and the pose solve have different
                    // boundary conditions. A free hem outside the support
                    // still moves with the connected piece of cloth.
                    shell::fairPoseKeys(layer.rest.points,layer.faces,layer.motionPins,
                        unsigned(nx),unsigned(ny),center,poses.projected,poses.reference,true);
                    // A tangent jump between two hosts must not be copied
                    // into a crease in a continuous piece of material.
                    for (unsigned k=0;k<poses.projected.size();++k) if (k!=center)
                        shell::limitContactStrain(layer.rest.points,layer.faces,layer.pinned,poses.projected[k]);
                    shell::fairSurfaceKeys(layer.rest.points,layer.faces,layer.motionPins,
                        unsigned(nx),unsigned(ny),center,poses.projected,true);
                }
                if (!poses.reference.empty() && !layer.dynamic && !layer.motionPins.empty()) {
                    // Measure motion against the actual anchors. Between
                    // supports, the inherited clothing grid is part of the
                    // drape, not a second estimate of the support's height.
                    for (auto& reference : poses.reference)
                        layer.extension.carryEdge(layer.rest.points,layer.motionPins,reference);
                    shell::sharePitchResidual(layer.motionPins,unsigned(nx),unsigned(ny),center,
                        poses.projected,poses.reference);
                }
                if (parameter==yawPitch && !layer.dynamic &&
                        (layer.surfaceAttachment || layer.edgeAttachment || !layer.supports.empty())) {
                    const auto& held=layer.supports.empty() ? layer.pinned : layer.motionPins;
                    for (unsigned k=0;k<poses.projected.size();++k) if (k!=center)
                        shell::limitContactStrain(layer.rest.points,layer.faces,held,poses.projected[k]);
                    shell::protectInterpolation(layer.rest.points,layer.faces,held,
                        unsigned(nx),unsigned(ny),center,poses.projected,
                        [&](unsigned k,std::size_t i) { return poses.inherited[k].points[i]; },true);
                }
                if (std::ranges::equal(poses.projected,poses.inherited,{},std::identity{},&Pose::points)) continue;
                const auto binding=std::dynamic_pointer_cast<Binding>(parameter->getBinding(layer.part,"deform"));
                std::vector<compat::Slice<float>> offsets(nx*ny);
                for (unsigned x=0;x<nx;++x) for (unsigned y=0;y<ny;++y) {
                    const auto& posed=poses.inherited[x*ny+y];
                    const auto& target=poses.projected[x*ny+y];
                    if (std::ranges::equal(target,posed.points)) continue;
                    const auto old=binding ? binding->getValue({x,y}).vertexOffsets : nicxlive::core::math::Vec2Array{};
                    const auto toLocal=inverse(layer.dynamic ? layer.rest.frame : posed.frame);
                    const auto origin=toPlane(toLocal,{});
                    compat::Slice<float> values;
                    for (std::size_t i=0;i<target.size();++i) {
                        const auto p=layer.rest.points[i],q=posed.points[i],r=target[i];
                        const auto delta=controls_detail::projectedContourResidual(
                            {p[0],p[1]},{q[0],q[1]},{r[0],r[1]},layer.dynamic,[&](contracts::Point2 point) {
                                return inheritedContourPoint(point,layer.rest.points,posed.points,layer.faces);
                            });
                        const auto offset=add(toPlane(toLocal,{delta[0],delta[1]}),origin,-1.);
                        const auto prior=i<old.size() ? old.at(i) : nicxlive::core::math::Vec2{};
                        values.append(float(prior.x+offset[0]));
                        values.append(float(prior.y+offset[1]));
                    }
                    offsets[x*ny+y]=std::move(values);
                }
                if (parameter==roll) rollParts.insert(layer.part->getUUID());
                recordPartOperation(log,layer.part->getUUID(),rule,
                    parameter->getUUID());
                if (!poses.reference.empty() && !layer.dynamic && !layer.motionPins.empty()) {
                    assignNative(log[log.size()-1],"coupled_angles",true);
                    if (chestCovers && coupledCovers) coupledCovers->insert(layer.part->getUUID());
                }
                if (!layer.supports.empty()) {
                    Array drivers;
                    for (const auto& host : layer.supports) drivers.append(host->getUUID());
                    assignNative(log[log.size()-1],"drivers",drivers);
                }
                if (layer.edgeAttachment) assignNative(log[log.size()-1],"garment_edge",true);
                if (shoulders || !layer.junction.empty() || layer.edgeAttachment || layer.surfaceAttachment)
                    assignNative(log[log.size()-1],"driver",layer.body->getUUID());
                if (layer.fittedAnchors) {
                    assignNative(log[log.size()-1],"fitted_anchors",static_cast<std::uint32_t>(layer.fittedAnchors));
                    assignNative(log[log.size()-1],"reach",layer.reach);
                }
                if (!layer.junction.empty()) {
                    Array indices;
                    for (const auto& [i,j] : layer.junction) {
                        indices.append(static_cast<std::uint32_t>(i));
                        indices.append(static_cast<std::uint32_t>(j));
                    }
                    assignNative(log[log.size()-1],"neck_contact_pairs",indices);
                    assignNative(log[log.size()-1],"reach",layer.reach);
                }
                const compat::Slice<float> zero(std::vector<float>(layer.rest.points.size()*2));
                const auto context=editorContext({layer.part});
                context->parameters({parameter});context->hasExplicitKeyPoint(true);
                for (unsigned x=0;x<nx;++x) for (unsigned y=0;y<ny;++y) {
                    const compat::Vec2u key{x,y};
                    const auto& values=offsets[x*ny+y];
                    if (values.empty() && binding && binding->isSet({x,y})) continue;
                    context->keyPoint(key);
                    const auto result=commandSource([&] {
                        return createNativeObject<commands::model::set_deform_binding::SetDeformBindingCommand>(
                            compat::RetainedString::fromStaticLiteral("deform"),values.empty() ? zero : values,true,false);
                    },[&] { return context; });
                    enforceNativeLazy(result->succeeded,[&] { return result->message; },__LINE__);
                }
            }
            puppet->update();
        }
    });
    return rollParts;
}

// A neck painted only up to the neutral jaw (often part of the torso)
// has no skin behind the chin when the face looks up. Measure its actual
// underlap, then extend only the exposed end of that skin in Face keys.
void fitJawContact(const Json& state,const Json& program,Task task,Array& operations) {
    const auto surface=program.sourceObjectRef().if_contains("head_fitted_surface");
    if (!surface || !surface->sourceObjectRef().if_contains("painted_rim")) return;
    const auto chin=ngRigPoint(indexNative(program,"neck_roll_top"));
    const auto base=ngRigPoint(indexNative(program,"neck_roll_base"));
    const auto fit=ngRigNumbers(indexNative(program,"head_anatomical_fit"));
    const double radius=head_template::neck.front()[1]*fit[2];
    if (radius<=0. || base[1]<=chin[1]) return;
    const auto face=uuid(indexNative(*surface,"skin_part"));
    std::optional<std::uint32_t> grid;
    for (const auto& target : indexNative(state,"targets").sourceArrayValue())
        if (uuid(indexNative(target,"part"))==face) grid=uuid(indexNative(target,"grid"));
    if (!grid) return;

    // Probe the connected patch at the jaw. Do not count shadows, bands
    // or another layer merely crossing behind the head as neck coverage.
    constexpr int samples=64;
    const double step=2.*radius/samples;
    compat::Slice<contracts::Point2> probes;
    for (int i=0;i<=samples;++i) probes.append(contracts::Point2{chin[0],chin[1]-i*step});
    std::optional<std::uint32_t> skin;
    double cover=0.;
    for (const auto& m : indexNative(state,"materials").sourceArrayValue()) {
        const auto role=stringGet(m,"role","");
        if ((role!="torso" && role!="neck") || get(m,"static",false).as_bool() ||
                get(m,"multiply_layer",false).as_bool() || m.sourceObjectRef().if_contains("support_part") ||
                m.sourceObjectRef().if_contains("receiver")) continue;
        compat::Slice<bool> hit;
        observation::ngRigAlphaCoverage(m,probes,compat::RetainedString::fromStaticLiteral("alpha_runs_32"),&hit);
        std::size_t n=0;
        while (n<hit.size() && hit[n]) ++n;
        if (n && n*step>cover) { cover=n*step; skin=uuid(indexNative(m,"uuid")); }
    }
    if (!skin || cover>=2.*radius) return;
    std::vector<contracts::Point3> shell,rim;
    for (const auto& p : indexNative(*surface,"points").sourceArrayValue()) {
        const auto v=ngRigNumbers(p);
        shell.push_back({v[0],v[1],v[2]});
    }
    for (const auto& p : ngRigPoints(indexNative(*surface,"painted_rim")))
        rim.push_back({p[0],p[1],head_surface::frontDepthAt(shell,p)});
    if (rim.empty()) return;
    struct Sample { unsigned x,y; double lift; };
    std::vector<Sample> keys;
    double largest=0.;
    for (const auto& pose : indexNative(state,"native_head_keys").sourceArrayValue()) {
        if (uuid(indexNative(pose,"grid"))!=*grid) continue;
        const auto key=ngRigNumbers(indexNative(pose,"key"));
        const auto value=ngRigNumbers(indexNative(pose,"value"));
        const auto m=ngRigNumbers(indexNative(pose,"projection"));
        const auto project=[&](contracts::Point3 p) {return head_surface::project(p,{m.data(),m.size()});};
        auto a=project(rim.back());
        double jaw=-std::numeric_limits<double>::infinity();
        for (const auto& p : rim) {
            const auto b=project(p);
            if ((a[0]<=chin[0])!=(b[0]<=chin[0]))
                jaw=std::max(jaw,std::lerp(a[1],b[1],(chin[0]-a[0])/(b[0]-a[0])));
            a=b;
        }
        // Preserve a small overlap for interpolation, never more than
        // the original painting. A missing intersection is not a contact.
        const double lift=std::isfinite(jaw) && (value[0]!=0. || value[1]!=0.) ?
            std::max(0.,chin[1]-jaw-std::max(0.,cover-4.*step)) : 0.;
        keys.push_back({unsigned(key[0]),unsigned(key[1]),lift});
        largest=std::max(largest,lift);
    }
    if (largest<=0.) return;
    task->runOnMainThread([&] {
        const auto puppet=project::incActivePuppet();
        const auto part=std::dynamic_pointer_cast<nicxlive::core::nodes::Part>(puppet->findNodeById(*skin));
        const auto look=rigParameter(state,puppet,"Face::Yaw-Pitch");
        if (!part || !look || look->getBinding(part,"deform")) return;
        const auto frame=inverse(puppet->root->transform().matrix())*part->transform().matrix();
        const auto back=inverse(frame);
        const auto upward=add(toPlane(back,{0.,-largest}),toPlane(back,{}),-1.);
        std::vector<XY> rest,offsets;
        std::vector<bool> fixed;
        for (const auto v : part->getVertices()) {
            rest.push_back({v.x,v.y});
            const auto p=toPlane(frame,rest.back());
            const double width=jointFade(2.-std::abs(p[0]-chin[0])/radius);
            const double height=jointFade((base[1]-p[1])/(base[1]-chin[1]+cover));
            const auto i=offsets.size();
            const bool seam=std::ranges::any_of(part->weldedLinks,[&](const auto& link) {
                return i<link.indices.size() && link.indices[i]>=0;
            });
            fixed.push_back(seam || width*height==0.);
            offsets.push_back(fixed.back() ? XY{} : add({},upward,width*height));
        }
        std::vector<std::array<std::size_t,3>> faces;
        const auto& indices=part->getMesh().indices;
        for (std::size_t i=0;i+2<indices.size();i+=3)
            faces.push_back({std::size_t(indices[i]),std::size_t(indices[i+1]),std::size_t(indices[i+2])});
        // All keys move along the same axis. Limit once at full excursion
        // so intermediate keys and their linear interpolation stay ordered.
        limitOutlineFolds(rest,faces,fixed,offsets);
        const auto context=editorContext({part});
        context->parameters({look});
        context->hasExplicitKeyPoint(true);
        for (const auto& key : keys) {
            compat::Slice<float> values;
            for (const auto& d : offsets) for (double v : d) values.append(float(v*key.lift/largest));
            context->keyPoint({key.x,key.y});
            const auto result=commandSource([&] {
                return createNativeObject<commands::model::set_deform_binding::SetDeformBindingCommand>(
                    compat::RetainedString::fromStaticLiteral("deform"),values,true,false);
            },[&] {return context;});
            enforceNativeLazy(result->succeeded,[&] {return result->message;},__LINE__);
        }
        recordPartOperation(operations,*skin,"jaw_contact",look->getUUID());
    });
}

}

Json applyFittedBodyContours(Json state, const Json& program, Task task) {
    Array operations;
    if (!task->targetScope()) fitJawContact(state,program,task,operations);
    const auto outlines=get(state,"fitted_body_outlines",Array{}).sourceArrayValue();
    if (outlines.empty()) {
        repairWeldedBodyRoll(state,task,operations);
        assignNative(state,"part_operations",operations);
        return state;
    }
    Array applied, authored, zeroResidual;
    std::set<std::uint32_t> adjustedShoulders;
    SharedWeldFaces shoulderFaces;
    ShoulderTransitions shoulders;
    task->runOnMainThread([&] {
        const auto puppet = project::incActivePuppet();
        const auto root = std::dynamic_pointer_cast<RigRoot>(puppet->findNodeById(uuid(indexNative(state,"rigRoot"))));
        const auto parameter = rigParameter(state,puppet,"Body::Yaw-Pitch");
        const auto neutral = parameter->findClosestKeypoint(parameter->defaults);
        const auto rigToWorld = root->transform().matrix();
        const auto worldToRig = inverse(rigToWorld);
        using Key = std::pair<unsigned,unsigned>;
        const auto nx = parameter->axisPoints[0].size(), ny = parameter->axisPoints[1].size();
        struct PartPose {
            std::vector<XY> points;
            std::vector<XY> unjoined;
            Matrix rigToPart;
        };
        std::map<std::uint32_t,std::vector<PartPose>> inherited;
        std::map<std::uint32_t,std::vector<Matrix>> gridFrames;
        for (const auto& contour : outlines) {
            const auto id = uuid(indexNative(contour,"part"));
            if (task->acceptsTarget(id)) {
                inherited.try_emplace(id,nx*ny);
                gridFrames.try_emplace(uuid(indexNative(contour,"grid")),nx*ny);
            }
        }
        std::map<std::uint32_t,std::set<std::uint32_t>> shoulderPartners;
        std::map<std::uint32_t,std::set<std::size_t>> shoulderRims;
        for (const auto& pair : get(state,"shoulder_pairs",Array{}).sourceArrayValue()) {
            if (stringGet(pair,"status","")!="applied_readback_verified") continue;
            const auto source=uuid(indexNative(pair,"source")), target=uuid(indexNative(pair,"target"));
            shoulderPartners[source].insert(target);
            shoulderPartners[target].insert(source);
            const auto follower=std::dynamic_pointer_cast<nicxlive::core::nodes::Part>(puppet->findNodeById(source));
            if (!follower || !task->acceptsTarget(source) || !task->acceptsTarget(target)) continue;
            for (const auto& link : follower->weldedLinks) if (link.targetUUID==target && link.weight==0.f) {
                for (const auto vertex : ngRigNumbers(get(pair,"outer_rim",Array{}))) {
                    const auto i=static_cast<std::size_t>(vertex);
                    if (i>=link.indices.size() || link.indices[i]<0) continue;
                    shoulderRims[source].insert(i);
                    shoulderRims[target].insert(static_cast<std::size_t>(link.indices[i]));
                }
                appendWeldFaces(shoulderFaces,target,*follower,link);
                if (inherited.contains(source)) shoulders.drivers[source].insert(target);
            }
        }
        // Record the actual inherited artwork before adding any residual keys.
        for (unsigned x=0; x<nx; ++x) for (unsigned y=0; y<ny; ++y) {
            ngRigCheckpoint(task);
            parameter->value = parameter->unmapValue({parameter->axisPoints[0][x],parameter->axisPoints[1][y]});
            if (x!=neutral.x || y!=neutral.y) shoulders.sampleFree(puppet,[&] {
                for (const auto& [id,peers] : shoulders.drivers) {
                    const auto part=std::dynamic_pointer_cast<nicxlive::core::nodes::Part>(puppet->findNodeById(id));
                    const auto matrix=worldToRig*part->meshOverlayMatrix();
                    auto& free=inherited.at(id)[x*ny+y].unjoined;
                    for (const auto p : part->meshOverlayPoints()) free.push_back(toPlane(matrix,{p.x,p.y}));
                }
            });
            puppet->update();
            for (auto& [id,frames] : gridFrames)
                frames[x*ny+y]=worldToRig*gridNode(puppet,id)->getDynamicMatrix();
            for (auto& [id,poses] : inherited) {
                const auto part = std::dynamic_pointer_cast<nicxlive::core::nodes::Drawable>(puppet->findNodeById(id));
                if (!part) continue;
                auto& pose = poses[x*ny+y];
                const auto matrix=worldToRig*part->meshOverlayMatrix();
                pose.rigToPart=inverse(matrix);
                const auto vertices=part->meshOverlayPoints();
                for (std::size_t i=0;i<vertices.size();++i) {
                    const auto p=vertices.at(i);
                    pose.points.push_back(toPlane(matrix,{p.x,p.y}));
                }
            }
        }
        parameter->value = parameter->defaults;
        puppet->update();
        using Packet=commands::depth::bone::DepthBoneGpuOffsetPacket;
        std::map<std::pair<std::uint32_t,Key>,Packet> packets;
        std::map<std::pair<std::uint32_t,Key>,outline::Rim> motions,skinMotions;
        std::map<std::size_t,shell::PanelRim> panelRims;
        struct PartContour {
            std::shared_ptr<nicxlive::core::nodes::Part> part;
            std::uint32_t grid;
            std::vector<XY> local;
            std::vector<std::array<std::size_t,3>> faces;
            std::vector<bool> pinned;
            bool dynamic;
            std::vector<double> shoulderDistances;
            double shoulderSpan{};
            std::vector<std::size_t> sheets;
            std::map<std::uint32_t,std::vector<bool>> contacts;
            std::vector<bool> rim;
            std::vector<std::vector<XY>> front;
            std::vector<double> skinWeights;
            std::vector<shell::Anchor> anchors;
            std::vector<XY> drawing;
            std::vector<shell::Profile> profiles;
            std::vector<bool> shoulderSupport;
            std::vector<double> shoulderFreedom;
            std::optional<std::size_t> panelSheet;
            bool chestFront{};
            std::uint32_t projectionGrid{};
        };
        std::vector<PartContour> parts;
        for (const auto& contour : outlines) {
            ngRigCheckpoint(task);
            const auto id = uuid(indexNative(contour,"part")), grid = uuid(indexNative(contour,"grid"));
            const auto part = std::dynamic_pointer_cast<nicxlive::core::nodes::Part>(puppet->findNodeById(id));
            if (!part || !task->acceptsTarget(id)) continue;
            if (parameter->getBinding(part,"deform")) {
                authored.append(id);
                continue;
            }
            const auto mapping = textureMapping(part);
            std::vector<XY> restMesh;
            for (const auto p : ngRigPoints(indexNative(mapping,"vertices")))
                restMesh.push_back({p[0],p[1]});
            const auto triangles = indexNative(mapping,"triangles");
            const auto sections = indexNative(contour,"sections").sourceArrayValue();
            const auto& poses = inherited.at(id);
            const auto& neutralPose=poses[neutral.x*ny+neutral.y];
            const auto& rest=neutralPose.points;
            enforceNative(rest.size()==restMesh.size(),"Contour mesh changed after pose sampling",__LINE__);
            std::vector<bool> pinned(rest.size());
            for (const auto& link : part->weldedLinks) {
                if (link.weight==1.f && shoulderFaces.contains(id) &&
                    shoulderPartners.at(id).contains(link.targetUUID)) continue;
                for (std::size_t v=0; v<link.indices.size() && v<pinned.size(); ++v)
                    if (link.indices[v]>=0) pinned[v]=true;
            }
            std::vector<std::array<std::size_t,3>> faces;
            for (const auto& triangle : triangles.sourceArrayValue()) {
                const auto indices = ngRigNumbers(triangle);
                faces.push_back({std::size_t(indices[0]),std::size_t(indices[1]),std::size_t(indices[2])});
            }
            std::vector<outline::Section> local;
            std::vector<XYZ> samples;
            for (const auto& record : sections) {
                const auto q=ngRigNumbers(indexNative(record,"plane"));
                auto& section=local.emplace_back(outline::Section{
                    {q[0],q[1]},{q[2],q[3]},ngRigNumber(indexNative(record,"radius")),samples.size(),samples.size(),{}});
                double best = section.radius;
                for (const auto face : faces) {
                    const auto a=rest[face[0]], b=rest[face[1]], c=rest[face[2]];
                    const auto u = add(b,a,-1.), v = add(c,a,-1.);
                    if (std::abs(u[0]*v[1]-u[1]*v[0])<1.e-8) continue;
                    const auto weight = geometry::ngRigClosestTriangleWeights({q[0],q[1]},
                        {a[0],a[1]},{b[0],b[1]},{c[0],c[1]});
                    const auto closest = add(add(add({},a,weight[0]),b,weight[1]),c,weight[2]);
                    if (const auto d=distance(closest,section.edge); d<best) {
                        best=d;
                        section.triangle=face;
                        section.weights={weight[0],weight[1],weight[2]};
                    }
                }
                const auto path=get(record,"side_path",Array{}).sourceArrayValue();
                if (path.empty()) continue;
                section.sheet=ngRigUnsigned(indexNative(record,"sheet"));
                for (const auto& sample : path) {
                    const auto v = ngRigNumbers(sample);
                    samples.push_back({v[0],v[1],v[2]});
                }
                section.sampleEnd=samples.size();
            }
            // A separate chest sheet inherits its own Grid, but its volume
            // is part of the torso. The same depth sample can have different
            // bone weights on grids with different extents. Project both
            // the front and exposed side using the shared anatomical frame.
            auto projection=grid;
            if (get(contour,"chest_front",false).as_bool()) {
                const auto own=root->findBindingIndex(grid);
                const auto parent=gridNode(puppet,grid)->parentPtr();
                std::set<std::uint32_t> candidates;
                for (const auto& other : outlines) {
                    if (!get(other,"skin_front",false).as_bool()) continue;
                    const auto support=uuid(indexNative(other,"grid"));
                    const auto index=root->findBindingIndex(support);
                    if (own<0 || index<0 || !gridFrames.contains(support) ||
                            gridNode(puppet,support)->parentPtr()!=parent) continue;
                    if (std::ranges::equal(root->bindings[own].sourceBoneUuids,
                            root->bindings[index].sourceBoneUuids)) candidates.insert(support);
                }
                if (candidates.size()==1) projection=*candidates.begin();
            }
            const auto carrier=gridNode(puppet,projection);
            bool dynamicGrid=false;
            for (auto parent=part->parentPtr();parent && parent!=root;parent=parent->parentPtr())
                if (const auto ancestor=std::dynamic_pointer_cast<nicxlive::core::nodes::GridDeformer>(parent))
                    dynamicGrid|=ancestor->dynamic;
            const auto bindingIndex=root->findBindingIndex(projection);
            enforceNative(bindingIndex>=0,"Contour grid is missing its depth binding",__LINE__);
            auto& depthBinding=root->bindings[static_cast<std::size_t>(bindingIndex)];
            const auto source=depthBinding.sourceSetting(depthBinding.sourceBoneUuids[0]);
            auto& input=parts.emplace_back(PartContour{
                part,grid,std::move(restMesh),std::move(faces),std::move(pinned),dynamicGrid,
                {},0.,{},{},{},{},{},{},{},{},{},{}});
            input.chestFront=get(contour,"chest_front",false).as_bool();
            input.projectionGrid=projection;
            for (const auto& sheet : get(contour,"sheets",Array{}).sourceArrayValue())
                input.sheets.push_back(ngRigUnsigned(sheet));
            if (const auto partners=shoulderPartners.find(id);partners!=shoulderPartners.end()) {
                std::vector<XY> anchors;
                std::vector<bool> shoulder(rest.size());
                const auto& rim=shoulderRims[id];
                for (const auto& link : part->weldedLinks) {
                    if (!partners->second.contains(link.targetUUID)) continue;
                    const bool receiving=link.weight==0.f && shoulders.drivers.contains(id);
                    if (receiving) input.contacts.try_emplace(link.targetUUID,rest.size());
                    for (std::size_t i=0;i<rest.size() && i<link.indices.size();++i) {
                        if (link.indices[i]<0 || shoulder[i]) continue;
                        if (rim.contains(i)) {
                            if (receiving) {
                                if (input.rim.empty()) input.rim.resize(rest.size());
                                input.rim[i]=true;
                            }
                            continue;
                        }
                        shoulder[i]=true;
                        if (receiving) input.contacts.at(link.targetUUID)[i]=true;
                        anchors.push_back(rest[i]);
                    }
                }
                for (const auto& face : input.faces) for (std::size_t i=0;i<3;++i) {
                    const auto a=face[i],b=face[(i+1)%3];
                    if (shoulder[a]!=shoulder[b]) input.shoulderSpan=std::max(input.shoulderSpan,distance(rest[a],rest[b]));
                }
                if (input.shoulderSpan>0.) {
                    input.shoulderDistances.resize(rest.size(),std::numeric_limits<double>::infinity());
                    for (std::size_t i=0;i<rest.size();++i) for (const auto anchor : anchors)
                        input.shoulderDistances[i]=std::min(input.shoulderDistances[i],distance(rest[i],anchor));
                }
            }
            if (const auto shared=shoulderFaces.find(id);shared!=shoulderFaces.end())
                input.faces.insert(input.faces.end(),shared->second.begin(),shared->second.end());
            const auto sideCount=samples.size();
            if (const auto* chart=contour.sourceObjectRef().if_contains("front_samples")) {
                const auto values=ngRigNumbers(*chart);
                const auto front=outline::frontSamples(rest,values);
                if (!front.empty()) {
                    samples.insert(samples.end(),front.begin(),front.end());
                    input.front.resize(nx*ny);
                    if (get(contour,"skin_front",false).as_bool()) {
                        input.skinWeights.resize(rest.size(),1.);
                        // Retain the existing socket attachment on a neck
                        // painted into the trunk. Use its original falloff.
                        if (!task->targetScope()) {
                            const auto targets=rigTargets(task,state);
                            const auto joint=[&](std::string_view endpoint) {
                                return commands::depth::bone::detail::depthBoneNodeRestPosition(
                                    root,rigBone(root,*targets,endpoint));
                            };
                            const auto base=joint("rig/bone/head_root"),sternum=joint("rig/bone/neck_base");
                            const auto left=joint("rig/bone/elbow.L"),right=joint("rig/bone/elbow.R");
                            const ext::JointFalloff neck(base,sternum,left,right);
                            input.shoulderSupport=shell::shoulderSupport(rest,input.faces,input.contacts,
                                {neck.x,neck.y},{neck.dx,neck.dy},neck.length);
                            // An unwelded shoulder is still supported by the clavicle in the grid.
                            // Preserve that share of the inherited motion when replacing the
                            // front at Part resolution. A real seam retains its own solver.
                            const ClavicleFrame frame(neck,sternum,left,right);
                            const auto side=[&](XY p) { return dot(add(p,frame.base,-1.),frame.across)<0. ? 0 : 1; };
                            std::array<bool,2> welded{};
                            for (const auto& [driver,seam] : input.contacts)
                                for (std::size_t i=0;i<seam.size();++i) if (seam[i]) welded[side(rest[i])]=true;
                            const auto socket=joint("rig/bone/head_top");
                            input.shoulderFreedom.resize(rest.size(),1.);
                            for (std::size_t i=0;i<rest.size();++i) {
                                const auto p=rest[i];
                                if (!welded[side(p)]) {
                                    const auto support=frame.sample(p,missing);
                                    input.shoulderFreedom[i]=1.-support.weight*support.shoulder;
                                }
                                input.skinWeights[i]=(1.-neck.weight(p[0],p[1],socket))*input.shoulderFreedom[i];
                            }
                        }
                    }
                }
            }
            const auto volumeStart=samples.size();
            std::optional<shell::FrontSections> volume;
            if (const auto* shape=contour.sourceObjectRef().if_contains("outline_vertices")) {
                const auto points=ngRigNumbers(*shape),indices=ngRigNumbers(indexNative(contour,"outline_triangles"));
                for (std::size_t i=0;i+2<points.size();i+=3) samples.push_back({points[i],points[i+1],points[i+2]});
                std::vector<fit3d::Triangle> faces3d;
                for (std::size_t i=0;i+2<indices.size();i+=3)
                    faces3d.push_back({unsigned(indices[i]),unsigned(indices[i+1]),unsigned(indices[i+2])});
                volume.emplace(std::span<const XYZ>(samples).subspan(volumeStart),std::move(faces3d));
                input.profiles.resize(nx*ny);
                auto& restProfile=input.profiles[neutral.x*ny+neutral.y];
                restProfile=volume->profile();
                if (const auto* sheet=contour.sourceObjectRef().if_contains("panel_sheet"))
                    input.panelSheet=ngRigUnsigned(*sheet);
                const auto ink=ngRigNumbers(indexNative(contour,"outline_drawing"));
                for (std::size_t j=0;j+1<ink.size();j+=2) {
                    const XY p{ink[j],ink[j+1]};
                    if (input.panelSheet &&
                        (p[1]<restProfile.bounds[1].low || p[1]>restProfile.bounds[1].high)) continue;
                    for (const auto& face : input.faces) {
                        const auto a=rest[face[0]],b=rest[face[1]],c=rest[face[2]];
                        const auto u=add(b,a,-1.),v=add(c,a,-1.),q=add(p,a,-1.);
                        const auto det=u[0]*v[1]-u[1]*v[0];
                        if (std::abs(det)<1.e-8) continue;
                        const auto s=(q[0]*v[1]-q[1]*v[0])/det,t=(u[0]*q[1]-u[1]*q[0])/det;
                        if (s< -1.e-6 || t< -1.e-6 || s+t>1.000001) continue;
                        input.anchors.push_back({face,{1.-s-t,s,t}});
                        input.drawing.push_back(p);
                        break;
                    }
                }
                if (input.panelSheet) panelRims[*input.panelSheet].include(restProfile,input.drawing);
            }
            if (samples.empty()) continue;
            const auto spacing=sideCount ? ngRigNumber(indexNative(sections[0],"spacing")) : 0.;
            const auto pixel=sideCount ? ngRigNumber(indexNative(sections[0],"pixel")) : 0.;
            for (unsigned x=0;x<nx;++x) for (unsigned y=0;y<ny;++y) {
                    const compat::Vec2u key{x,y};
                    if (x==neutral.x && y==neutral.y) {
                        if (input.chestFront && !input.front.empty()) input.front[x*ny+y]=rest;
                        continue;
                    }
                    // A chest still needs its material trajectory at zero yaw.
                    // Other sheets retain the grid and welded pitch pose.
                    if (x==neutral.x && !input.chestFront) {
                        if (!input.front.empty()) input.front[x*ny+y]=poses[x*ny+y].points;
                        continue;
                    }
                    auto [packet,inserted]=packets.try_emplace({projection,Key{x,y}});
                    if (inserted) {
                        compat::RetainedStringSlice error;
                        enforceNativeLazy(commands::depth::bone::ngBuildDepthBoneGpuOffsetPacket(
                            root,&depthBinding,carrier,
                            parameter,key,packet->second,error,false,false),
                            [&] { return nativeText({error.view()}); },__LINE__);
                    }
                    const auto projected=projectContourSamples(packet->second,samples,
                        gridFrames.at(projection)[x*ny+y],source.depthScale,source.depthOffset*packet->second.worldScale,task);
                    const auto& pose=poses[x*ny+y];
                    if (!input.front.empty()) {
                        auto& panel=input.front[x*ny+y];
                        panel.assign(projected.begin()+sideCount,projected.begin()+volumeStart);
                        for (std::size_t i=0;i<panel.size();++i) {
                            if (input.pinned[i]) panel[i]=pose.points[i];
                            else if (input.panelSheet) {
                                // Do not extrapolate the bodice through the
                                // apron when one drawable spans both charts.
                                const auto& h=input.profiles[neutral.x*ny+neutral.y].bounds[1];
                                if (rest[i][1]<h.low || rest[i][1]>h.high) panel[i]=pose.points[i];
                            }
                            else if (!input.skinWeights.empty())
                                panel[i]=add(pose.points[i],add(panel[i],pose.points[i],-1.),input.skinWeights[i]);
                        }
                    }
                    if (volume) input.profiles[x*ny+y]=volume->profile(std::span<const XY>(projected).subspan(volumeStart));
                    // Solve the original shoulder and exposed rim independently
                    // of the fitted front. The latter has its own side residual.
                    if (!input.skinWeights.empty()) {
                        skinMotions[{grid,Key{x,y}}].merge(outline::project(local,projected,
                            spacing,pixel,rest,input.front[x*ny+y]));
                    }
                    const auto& base=input.front.empty() || !input.skinWeights.empty()
                        ? pose.points : input.front[x*ny+y];
                    motions[{grid,Key{x,y}}].merge(outline::project(local,projected,spacing,pixel,rest,base));
            }
        }
        // Solve the arm before checking the torso triangles along its weld.
        std::stable_partition(parts.begin(),parts.end(),[&](const auto& input) {
            return shoulderFaces.contains(input.part->getUUID());
        });
        // The silhouette-bearing panels of one shell sample the same
        // continuous field across their joins. Clip artwork is absent from
        // these targets and follows the receiver only through clipping.
        for (const auto& input : parts) {
            ngRigCheckpoint(task);
            const auto& part=input.part;
            const auto id=part->getUUID();
            const auto& poses=inherited.at(id);
            const auto& neutralPose=poses[neutral.x*ny+neutral.y];
            const auto context=editorContext({part});
            context->parameters({parameter});
            context->hasExplicitKeyPoint(true);
            std::size_t changed=0;
            std::vector<std::vector<XY>> projectedKeys(poses.size());
            std::vector<std::vector<XY>> residuals(poses.size());
            const bool fitSkin=!input.skinWeights.empty();
            std::vector<std::vector<XY>> frontKeys(fitSkin ? poses.size() : 0),frontOffsets(frontKeys.size());
            std::vector<std::vector<double>> frontWeights(poses.size());
            bool hasContour=false;
            for (unsigned x=0;x<nx;++x) for (unsigned y=0;y<ny;++y) {
                if (x==neutral.x) continue;
                const auto sample=motions.find({input.grid,Key{x,y}});
                if (sample==motions.end()) continue;
                const auto k=x*ny+y;
                auto& offsets=residuals[k];
                offsets.resize(neutralPose.points.size());
                auto& weights=frontWeights[k];
                const auto* skin=fitSkin ? &skinMotions.at({input.grid,Key{x,y}}) : nullptr;
                if (skin) {
                    weights.resize(offsets.size());
                    frontOffsets[k].resize(offsets.size());
                }
                for (std::size_t i=0;i<offsets.size();++i) {
                    if (input.pinned[i]) continue;
                    const auto fade=[&](XY delta) {
                        if (input.shoulderDistances.empty()) return 1.;
                        const auto width=2.*std::max(input.shoulderSpan,std::hypot(delta[0],delta[1]));
                        return jointFade(input.shoulderDistances[i]/width);
                    };
                    auto offset=sample->second.offset(neutralPose.points[i],input.sheets);
                    if (skin) {
                        offsets[i]=add({},offset,fade(offset));
                        offset=skin->offset(neutralPose.points[i],input.sheets);
                    }
                    if (!input.front.empty()) {
                        // Subtract the evaluated grid once, then add only the
                        // newly exposed side beyond this same front surface.
                        offset=add(offset,add(input.front[k][i],poses[k].points[i],-1.));
                    }
                    const auto gain=fade(offset);
                    if (skin) {
                        frontOffsets[k][i]=add({},offset,gain);
                        weights[i]=gain*input.skinWeights[i];
                    } else offsets[i]=add({},offset,gain);
                    hasContour|=gain>0. && dot(offset,offset)>0.;
                }
            }
            std::vector<shell::WeldPose> trials;
            for (std::size_t k=0;k<poses.size();++k)
                trials.push_back({poses[k].unjoined,poses[k].points,residuals[k]});
            if (!input.contacts.empty()) {
                shoulders.patches[id].fit(neutralPose.points,input.faces,input.pinned,input.contacts,
                    trials,unsigned(nx),unsigned(ny),input.rim);
            }
            const auto transition=shoulders.patches.find(id);
            bool joined=false;
            for (unsigned x=0;x<nx;++x) for (unsigned y=0;y<ny;++y) {
                const auto& pose=poses[x*ny+y];
                const auto k=x*ny+y;
                auto& targets=projectedKeys[k];
                targets=pose.points;
                if (fitSkin && x==neutral.x) frontKeys[k]=targets;
                if (x==neutral.x && y==neutral.y) continue;
                if (transition!=shoulders.patches.end() && transition->second.apply(pose.unjoined,targets)) {
                    joined=true;
                    const auto key=ShoulderTransitions::MotionKey{id,parameter->getUUID(),x,y};
                    shoulders.capture(key,pose.unjoined,targets);
                    const auto origin=toPlane(rigToWorld,{});
                    auto& motion=shoulders.motions.at(key);
                    for (auto& delta : motion)
                        delta=add(toPlane(rigToWorld,delta),origin,-1.);
                }
                if (fitSkin && x==neutral.x) {
                    frontKeys[k]=targets;
                } else if (fitSkin) {
                    frontKeys[k]=targets;
                    const shell::WeldPose front{pose.unjoined,pose.points,frontOffsets[k],frontWeights[k]};
                    front.applyContour(frontKeys[k]);
                }
                if (!input.front.empty() && !fitSkin && x!=neutral.x) {
                    // Differences in sampled depth can pull adjacent vertices
                    // apart even while their triangle still has positive area.
                    // Limit the combined front and side motion relative to the
                    // solved weld before projecting any area constraints.
                    const auto base=targets;
                    trials[k].applyContour(targets);
                    shell::smoothFit(base,input.faces,input.pinned,targets);
                    shell::constrain(base,input.faces,input.pinned,targets);
                } else trials[k].applyContour(targets);
                repairProjectedPart(neutralPose.points,input.faces,input.pinned,targets,
                    transition!=shoulders.patches.end() ? 1024 : 96);
            }
            // A static grid interpolates the inherited and residual offsets
            // together. Valid keys can still fold between neighboring poses.
            if ((hasContour || joined || shoulderFaces.contains(id)) && !input.dynamic) {
                shell::protectInterpolation(neutralPose.points,input.faces,input.pinned,
                    unsigned(nx),unsigned(ny),unsigned(neutral.x*ny+neutral.y),projectedKeys,
                    [&](unsigned key,std::size_t vertex) { return poses[key].points[vertex]; },
                    joined || !input.front.empty(),!input.front.empty());
            }
            if ((fitSkin || !input.profiles.empty()) && nx>1 && ny>1) {
                const auto origin=unsigned(neutral.x*ny+neutral.y);
                // Preserve the resolved shoulder, including the transition on
                // the receiver. Only actual link pins skip the binding write.
                auto fixed=input.pinned;
                if (joined) for (std::size_t i=0;i<input.shoulderSupport.size();++i)
                    if (input.shoulderSupport[i]) fixed[i]=true;
                for (unsigned k=0;k<frontKeys.size();++k) if (k/ny!=neutral.x) {
                    auto& goal=frontKeys[k];
                    for (std::size_t i=0;i<fixed.size();++i) if (fixed[i]) goal[i]=projectedKeys[k][i];
                    shell::smoothFit(projectedKeys[k],input.faces,fixed,goal);
                    repairProjectedPart(neutralPose.points,input.faces,fixed,goal,1024);
                }
                if (fitSkin) for (unsigned y=0;y<ny;++y)
                    frontKeys[neutral.x*ny+y]=projectedKeys[neutral.x*ny+y];
                if (fitSkin) shell::fitFreeFront(neutralPose.points,input.faces,fixed,
                    unsigned(nx),unsigned(ny),origin,projectedKeys,frontKeys);
                // Rim ownership limits the outline solve. It is not a
                // physical weld. Do not force one corner to absorb a fold
                // by immobilising all its neighbours during area repair.
                const auto weldFixed=fixed;
                if (input.panelSheet) panelRims.at(*input.panelSheet).pinInterior(
                    input.profiles[origin],input.drawing,neutralPose.points,fixed);
                const auto inheritedPanel=input.panelSheet ? projectedKeys : std::vector<std::vector<XY>>{};
                const auto fitRows=[&](unsigned k,std::vector<XY>& mesh,std::span<const XY> front,
                        bool fitHeight=true) {
                    if (k/ny==neutral.x) return;
                    std::vector<XY> edge;
                    for (const auto& anchor : input.anchors) edge.push_back(anchor.point(mesh));
                    shell::fitOutlineRows(input.profiles[origin],input.profiles[k],input.drawing,
                        edge,input.faces,fixed,mesh,front,input.shoulderFreedom,input.panelSheet.has_value());
                    if (fitHeight && input.chestFront && k%ny!=neutral.y && front.empty()) {
                        edge.clear();
                        for (const auto& anchor : input.anchors) edge.push_back(anchor.point(mesh));
                        shell::fitOutlineColumns(input.profiles[origin],input.profiles[k],input.drawing,
                            edge,input.faces,fixed,mesh,input.shoulderFreedom);
                    }
                    if (input.panelSheet && !front.empty())
                        shell::constrain(inheritedPanel[k],input.faces,fixed,mesh);
                };
                for (unsigned k=0;k<input.profiles.size();++k) if (k/ny!=neutral.x && !input.anchors.empty()) {
                    auto& mesh=projectedKeys[k];
                    fitRows(k,mesh,{});
                    repairProjectedPart(neutralPose.points,input.faces,weldFixed,mesh,1024);
                }
                // Establish a valid starting mesh for the key-cell area
                // bounds, including triangles next to a fixed weld.
                const auto protectFront=[&](bool holdFrontal=true) {
                    if (input.dynamic) return;
                    shell::protectInterpolation(neutralPose.points,input.faces,weldFixed,
                        unsigned(nx),unsigned(ny),origin,projectedKeys,
                        [&](unsigned key,std::size_t vertex) { return poses[key].points[vertex]; },true,holdFrontal);
                };
                protectFront();
                if ((joined || !fitSkin) && !input.anchors.empty() && !input.profiles.empty() &&
                        (!input.front.empty() || input.panelSheet)) {
                    // Edge constraints and area repair can consume part of
                    // the requested exposure. Re-sample the actual ink after
                    // each solve, and advance with the same key-cell guard.
                    auto goal=projectedKeys;
                    for (unsigned k=0;k<goal.size();++k) if (k!=origin)
                        for (unsigned pass=0;pass<2;++pass)
                            fitRows(k,goal[k],input.front.empty() ? poses[k].points : input.front[k]);
                    shell::fitFreeFront(neutralPose.points,input.faces,fixed,
                        unsigned(nx),unsigned(ny),origin,projectedKeys,goal);
                    protectFront();
                }
                if (input.chestFront && !input.anchors.empty() && !input.profiles.empty()) {
                    // Solve the sheet across the whole pose lattice. Re-evaluate
                    // its painted boundary after fairing and transfer only the
                    // outstanding rim displacement through the same operator.
                    shell::fairSurfaceKeys(neutralPose.points,input.faces,fixed,
                        unsigned(nx),unsigned(ny),origin,projectedKeys);
                    const auto refineRim=[&](bool pitchedOnly) {
                        auto residual=projectedKeys;
                        for (unsigned k=0;k<residual.size();++k) {
                            if (!pitchedOnly || k%ny!=neutral.y) fitRows(k,residual[k],{},!pitchedOnly);
                            for (std::size_t i=0;i<fixed.size();++i)
                                residual[k][i]=add(residual[k][i],projectedKeys[k][i],-1.);
                        }
                        shell::fairSurfaceKeys(neutralPose.points,input.faces,fixed,
                            unsigned(nx),unsigned(ny),origin,residual);
                        for (unsigned k=0;k<projectedKeys.size();++k)
                            if (k/ny!=neutral.x && (!pitchedOnly || k%ny!=neutral.y))
                                for (std::size_t i=0;i<fixed.size();++i) if (!fixed[i])
                                    projectedKeys[k][i]=add(projectedKeys[k][i],residual[k][i]);
                    };
                    refineRim(false);
                    const bool sharedPitch=!input.dynamic && !input.front.empty();
                    if (sharedPitch) {
                        // Couple material heights before locking the frontal
                        // column. Do not fit a newly exposed side at zero yaw.
                        shell::fairPoseKeys(neutralPose.points,input.faces,fixed,
                            unsigned(nx),unsigned(ny),origin,projectedKeys,input.front,false,sharedPitch);
                        // Re-sample the turned rim horizontally at the solved
                        // heights. A second independent column fit would
                        // convert side exposure back into vertical motion.
                        for (unsigned k=0;k<projectedKeys.size();++k) if (k!=origin)
                            shell::limitContactStrain(neutralPose.points,input.faces,fixed,projectedKeys[k]);
                        // The pitched frontal keys now participate in the fit
                        // and need the same float-storage margin as the turns.
                        protectFront(false);
                        refineRim(true);
                        for (unsigned k=0;k<projectedKeys.size();++k) if (k/ny!=neutral.x && k%ny!=neutral.y)
                            shell::limitContactStrain(neutralPose.points,input.faces,fixed,projectedKeys[k]);
                    }
                    protectFront(!sharedPitch);
                }
                if (joined && fitSkin && !input.anchors.empty() && !input.profiles.empty()) {
                    auto goal=projectedKeys;
                    std::vector<bool> patch(fixed.size());
                    for (const auto& weld : transition->second.patches) weld.mark(patch);
                    const shell::Profile paint(input.drawing);
                    for (unsigned k=0;k<goal.size();++k) if (k/ny!=neutral.x) {
                        auto held=fixed;
                        for (std::size_t i=0;i<fixed.size();++i) if (!patch[i]) held[i]=true;
                        // The exposed side has no corresponding front sample.
                        // Keep its solved anchors while relaxing the interior.
                        for (const auto& anchor : input.anchors) for (auto i : anchor.face) {
                            const auto p=neutralPose.points[i];
                            const auto& span=paint.rows[0][int(paint.station(0,p[1])+.5)];
                            if (!span.valid()) continue;
                            const auto outward=p[0]-.5*(span.low+span.high);
                            if ((projectedKeys[k][i][0]-input.front[k][i][0])*outward>0.) held[i]=true;
                        }
                        shell::relaxWeldFront(neutralPose.points,input.faces,held,input.front[k],goal[k]);
                    }
                    // The endpoint solve does not constrain the interior of
                    // the key cell. Keep its Bernstein area bound, then
                    // account for storage precision on nearly collinear edges.
                    shell::fitFreeFront(neutralPose.points,input.faces,fixed,
                        unsigned(nx),unsigned(ny),origin,projectedKeys,goal);
                    protectFront();
                }
            }
            // A triangle straddling the seam can have just one free corner.
            // Use the final positions of its other corners, including any
            // repair on the driving mesh, when solving that free corner.
            if (shoulderFaces.contains(id)) for (const auto& link : part->weldedLinks) {
                if (link.weight!=1.f || !shoulderPartners.at(id).contains(link.targetUUID)) continue;
                const auto follower=inherited.find(link.targetUUID);
                if (follower==inherited.end()) continue;
                for (std::size_t k=0;k<projectedKeys.size();++k) {
                    if (k==neutral.x*ny+neutral.y) continue;
                    auto& points=follower->second[k].points;
                    for (std::size_t i=0;i<link.indices.size();++i)
                        if (link.indices[i]>=0) points[link.indices[i]]=projectedKeys[k][i];
                }
            }
            for (unsigned x=0;x<nx;++x) for (unsigned y=0;y<ny;++y) {
                    if (x==neutral.x && y==neutral.y) continue;
                    const compat::Vec2u key{x,y};
                    const auto& pose=poses[x*ny+y];
                    const auto& targets=projectedKeys[x*ny+y];
                    const auto rigToPart=input.dynamic ? neutralPose.rigToPart : pose.rigToPart;
                    const auto origin=toPlane(rigToPart,{});
                    std::vector<XY> fitted(input.local.size());
                    for (std::size_t i=0;i<fitted.size();++i) {
                        if (input.pinned[i]) continue;
                        const auto point=neutralPose.points[i];
                        const auto current=pose.points[i];
                        const auto target=targets[i];
                        if (target==current) continue;
                        const auto delta=controls_detail::projectedContourResidual(
                            {point[0],point[1]},{current[0],current[1]},{target[0],target[1]},input.dynamic,
                            [&](contracts::Point2 p) {
                                return inheritedContourPoint(p,neutralPose.points,pose.points,input.faces);
                            });
                        fitted[i]=add(toPlane(rigToPart,{delta[0],delta[1]}),origin,-1.);
                    }
                    if (input.dynamic) limitOutlineFolds(input.local,input.faces,input.pinned,fitted);
                    compat::Slice<float> offsets;
                    if (std::ranges::none_of(fitted,[](XY offset) { return dot(offset,offset)>1.e-8; }))
                        continue;
                    for (const auto delta : fitted) {
                        offsets.append(float(delta[0]));
                        offsets.append(float(delta[1]));
                    }
                    context->keyPoint(key);
                    const auto result = commandSource([&] {
                        return createNativeObject<commands::model::set_deform_binding::SetDeformBindingCommand>(
                            compat::RetainedString::fromStaticLiteral("deform"),offsets,true,false);
                    },[&] { return context; });
                    enforceNativeLazy(result->succeeded,[&] { return result->message; },__LINE__);
                    const auto saved = std::dynamic_pointer_cast<nicxlive::core::param::DeformationParameterBinding>(
                        parameter->getBinding(part,"deform"));
                    enforceNative(saved && saved->isSet({x,y}),"Body contour key was not saved",__LINE__);
                    const auto vertices = saved->getValue({x,y}).vertexOffsets;
                    enforceNative(vertices.size()*2==offsets.size(),"Body contour key changed the mesh size",__LINE__);
                    for (std::size_t j=0;j<vertices.size();++j)
                        enforceNative(std::abs(vertices[j].x-offsets[j*2])<.001f &&
                            std::abs(vertices[j].y-offsets[j*2+1])<.001f,
                            "Saved body contour differs from its solved residual",__LINE__);
                    ++changed;
            }
            if (changed) {
                if (joined) {
                    Json item=Object{};
                    assignNative(item,"part",id);
                    assignNative(item,"parameter",parameter->getUUID());
                    assignNative(item,"rule","shoulder_transition");
                    assignNative(item,"arm_rim_reach",transition->second.rimReach);
                    Array ranges;
                    for (const auto& fit : transition->second.ranges) {
                        Json row=Object{};
                        assignNative(row,"driver",fit.driver);
                        assignNative(row,"initial",fit.initial);
                        assignNative(row,"selected",fit.selected);
                        assignNative(row,"limit",fit.limit);
                        assignNative(row,"attempts",fit.attempts);
                        assignNative(row,"before",fit.before);
                        assignNative(row,"after",fit.after);
                        ranges.append(row);
                    }
                    assignNative(item,"ranges",ranges);
                    operations.append(item);
                }
                if (!input.shoulderDistances.empty()) adjustedShoulders.insert(id);
                auto binding = std::dynamic_pointer_cast<nicxlive::core::param::DeformationParameterBinding>(
                    parameter->getBinding(part,"deform"));
                // Explicit zeros retain the neutral outline and keep a correction
                // on one side from interpolating into an unaffected cell.
                compat::Slice<float> zero(std::vector<float>(input.local.size()*2));
                for (unsigned x=0; x<parameter->axisPoints[0].size(); ++x)
                    for (unsigned y=0; y<parameter->axisPoints[1].size(); ++y) {
                        if (binding->isSet({x,y})) continue;
                        context->keyPoint({x,y});
                        const auto result = commandSource([&] {
                            return createNativeObject<commands::model::set_deform_binding::SetDeformBindingCommand>(
                                compat::RetainedString::fromStaticLiteral("deform"),zero,true,false);
                        },[&] { return context; });
                        enforceNativeLazy(result->succeeded,[&] { return result->message; },__LINE__);
                    }
                applied.append(objectEvidence({{stringLiteralEvidence("part"),id},{stringLiteralEvidence("keys"),changed},
                    {stringLiteralEvidence("contour"),hasContour},{stringLiteralEvidence("dynamic"),input.dynamic},
                    {stringLiteralEvidence("fitted_front"),!input.front.empty()},
                    {stringLiteralEvidence("skin_front"),!input.skinWeights.empty()},
                    {stringLiteralEvidence("chest_front"),input.chestFront},
                    {stringLiteralEvidence("projection_grid"),input.projectionGrid},
                    {stringLiteralEvidence("shoulder_support_vertices"),joined ?
                        std::ranges::count(input.shoulderSupport,true) : 0},
                    {stringLiteralEvidence("outline_anchors"),input.anchors.size()},
                    {stringLiteralEvidence("shoulder_driver"),shoulderFaces.contains(id)}}));
            } else zeroResidual.append(id);
        }
        parameter->value = parameter->defaults;
        puppet->update();
    });
    Json report = Object{};
    assignNative(report,"applied",applied);
    assignNative(report,"authored_bindings",authored);
    assignNative(report,"zero_residual",zeroResidual);
    assignNative(state,"body_contour_corrections",report);
    // A driver's roll correction moves welded corners on its follower.
    // Sample transition triangles only after the driver keys are committed.
    std::set<std::uint32_t> shoulderDrivers;
    for (const auto& [driver,faces] : shoulderFaces)
        if (adjustedShoulders.erase(driver)) shoulderDrivers.insert(driver);
    repairWeldedBodyRoll(state,task,operations,&shoulderDrivers,&shoulderFaces);
    repairWeldedBodyRoll(state,task,operations,&adjustedShoulders,nullptr,&shoulders);
    Array upper;
    std::set<std::uint32_t> fittedParts;
    for (const auto& outline : outlines) {
        // An independently painted volume already follows the rib cage.
        // The fallback for loose upper clothing would copy the shoulder
        // displacement a second time. Real welded vertices were held in
        // the contour solve and remain on their original driver.
        if (get(outline,"chest_front",false).as_bool()) {
            fittedParts.insert(uuid(indexNative(outline,"part")));
            continue;
        }
        if (!get(outline,"fitted_contact",false).as_bool()) continue;
        fittedParts.insert(uuid(indexNative(outline,"part")));
        upper.append(outline);
    }
    for (const auto& item : get(state,"upper_surface_contacts",Array{}).sourceArrayValue())
        if (!fittedParts.contains(uuid(indexNative(item,"part")))) upper.append(item);
    const auto garments=alignFittedTrunkContacts(state,upper,authored,task,operations,"shoulder_contact",&shoulders);
    repairWeldedBodyRoll(state,task,operations);
    repairWeldedBodyRoll(state,task,operations,&garments);
    const auto contactParts=alignFittedTrunkContacts(state,outlines,authored,task,operations,"trunk_surface");
    repairWeldedBodyRoll(state,task,operations,&contactParts);
    // Finish the support before sampling its followers, including roll.
    for (const auto stage : {GarmentJoin::sleeve,GarmentJoin::panel,GarmentJoin::layer}) {
        const auto parts=smoothWeldedGarmentContours(state,authored,task,stage,operations);
        repairWeldedBodyRoll(state,task,operations,&parts);
    }
    const auto chestContacts=get(state,"fitted_chest_contacts",Array{}).sourceArrayValue();
    std::set<std::uint32_t> coupledCovers;
    const auto covers=alignFittedTrunkContacts(state,chestContacts,authored,task,operations,
        "chest_contact",nullptr,true,&coupledCovers);
    repairWeldedBodyRoll(state,task,operations,&covers);
    const auto layeredContacts=get(state,"fitted_garment_layer_contacts",Array{}).sourceArrayValue();
    const auto layerParts=alignFittedTrunkContacts(state,layeredContacts,authored,task,operations,
        "layer_contact",nullptr,false,&coupledCovers);
    repairWeldedBodyRoll(state,task,operations,&layerParts);
    assignNative(state,"part_operations",operations);
    return state;
}
}
