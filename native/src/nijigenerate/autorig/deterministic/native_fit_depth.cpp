#include "detail/native_stage.hpp"
#include "controls_skin.hpp"
#include "geometry.hpp"
#include "observation.hpp"
#include "../fit3d/artwork.hpp"
#include <nijigenerate/commands/depth/bone_commands.hpp>
#include <nijigenerate/commands/depth/bone_gpu_async.hpp>
#include <nijigenerate/commands/depth/bone_packet_build.hpp>
#include <nijigenerate/commands/depth/map_commands.hpp>
#include <nijigenerate/commands/model/set_deform_binding_commands.hpp>
#include <nijigenerate/commands/node/node_commands.hpp>
#include <nijigenerate/core/math/homogeneous.hpp>
#include <nijigenerate/core/math/source_matrix_inverse.hpp>
#include <nijigenerate/ext/nodes/exdepthbone_node.hpp>
#include <nijigenerate/ext/nodes/exdepthmapped.hpp>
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

    double projectedSpan() const { return distance(low_,high_); }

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

struct SkirtRim {
    const fit3d::FittedMesh& mesh;
    std::vector<XYZ> points;
    const Matrix rigToArtwork;
    std::vector<XY> rowBounds;

    SkirtRim(const fit3d::FittedMesh& mesh, const std::vector<XYZ>& vertices, Matrix transform)
        : mesh(mesh), points(vertices), rigToArtwork(transform) {
        const auto& mask = *mesh.mask;
        rowBounds.resize(mask.image.height,{missing,missing});
        for (std::size_t y=0; y<rowBounds.size(); ++y) {
            const auto row = mask.box[1]+double(y)+.5;
            for (auto x=mask.box[0]; x<mask.box[2]; ++x) {
                const auto column = x+.5;
                if (!mask.contains({column,row})) continue;
                auto& bounds = rowBounds[y];
                if (!std::isfinite(bounds[0])) bounds[0] = column;
                bounds[1] = column;
            }
        }
    }

    bool containsEdge(XY position, XY normal, double pixelStep) const {
        const auto p = toPlane(rigToArtwork,position);
        const auto n = add(toPlane(rigToArtwork,add(position,normal)),p,-1.);
        if (std::abs(n[0])<std::abs(n[1])) return false;
        const auto row = std::floor(p[1]-mesh.mask->box[1]);
        if (row<0 || row>=rowBounds.size()) return false;
        const auto bound = rowBounds[static_cast<std::size_t>(row)][n[0]>0.];
        const auto step = distance(toPlane(rigToArtwork,add(position,normal,pixelStep)),p);
        return std::abs(p[0]-bound)<=std::max(1.,2.*step);
    }

    std::vector<XYZ> crossSection(double y) const {
        std::vector<XYZ> samples;
        for (const auto& face : mesh.faces) for (std::size_t side=0; side<face.size(); ++side) {
            const auto a = face[side], b = face[(side+1)%face.size()];
            const auto p = points[a], q = points[b];
            if ((p[1]<y)==(q[1]<y)) continue;
            const auto t = (y-p[1])/(q[1]-p[1]);
            samples.push_back({std::lerp(p[0],q[0],t),y,std::lerp(p[2],q[2],t)});
        }
        return samples;
    }
};

struct Surface {
    std::string_view name, zone;
    std::set<std::string> parts, frontParts, backParts, paintedChest;
    bool rearFacing;
    bool conformsToTrunk;
    std::optional<SkirtRim> skirt;
    FittedDepthChart chart;
    Surface(const fit3d::FittedMesh& mesh, const Json& metadata, std::vector<XYZ> points, Matrix rigToArtwork)
        : name(mesh.name), zone(mesh.zone),
          rearFacing(stringGet(metadata,"outward","")=="rear"),
          conformsToTrunk(get(metadata,"conforms_to_trunk",false).as_bool()),
          skirt(mesh.mask && get(metadata,"circumferential_skirt",false).as_bool() ?
              std::optional<SkirtRim>(std::in_place,mesh,points,rigToArtwork) : std::nullopt),
          chart(points,mesh.faces) {
        for (const auto& mask : {mesh.mask,mesh.frontMask,mesh.reverseMask})
            if (mask) for (const auto& name : mask->names) parts.insert(fit3d::detail::artworkKey(name));
        for (const auto& layer : get(metadata,"painted_chest_layers",Array{}).sourceArrayValue()) {
            const auto key = fit3d::detail::artworkKey(layer.as_string().view());
            parts.insert(key);
            paintedChest.insert(key);
        }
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

    const Surface* surface(XY p) const {
        const Surface* selected = nullptr;
        auto nearest = rear ? std::numeric_limits<double>::infinity() : -std::numeric_limits<double>::infinity();
        // A painted shell and its supporting anatomy have different rims.
        // Preserve the shell's own boundary when extending its depth.
        for (const auto* candidate : painted.empty() ? anatomy : painted) {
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
    const auto anatomy = role.view()=="torso" || role.view()=="neck" || role.view()=="arm" ||
        role.view()=="hand" || role.view()=="leg" || role.view()=="foot";
    std::vector<const Surface*> chest;
    for (const auto& surface : surfaces) {
        const auto separatedSide = surface.name.ends_with(".L") || surface.name.ends_with(".R");
        if (limb && separatedSide && surface.name.back()!=side) continue;
        if (!result.name.empty() && surface.parts.contains(result.name)) result.painted.push_back(&surface);
        if (!result.rear && surface.paintedChest.contains(result.name)) chest.push_back(&surface);
        if (anatomy && limb && separatedSide && surface.zone=="anatomy") result.anatomy.push_back(&surface);
        if (anatomy && owner.view()=="torso" && (surface.zone=="torso" || surface.zone=="chest") &&
            (role.view()!="neck" || surface.name=="Neck")) result.anatomy.push_back(&surface);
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
                if (limb && (surface.name.ends_with(".L") || surface.name.ends_with(".R")) &&
                    surface.name.back()!=std::toupper(static_cast<unsigned char>(owner.back()))) continue;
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

// Keep both 3D faces of each inward section of the painted outline. The
// neutral anchor lies on the visible fitting surface just inside the edge.
Json contourSections(const Carrier& carrier, Matrix partFrame,
        const std::map<std::uint32_t,Json>& materials,Task task) {
    const auto size = ngRigNumbers(indexNative(carrier.material,"texture_size"));
    if (size[0]<=1. || size[1]<=1.) return Array{};
    const auto outline = observation::ngRigAlphaContour(carrier.material,task);
    const auto points = ngRigPoints(indexNative(outline,"points"));
    const auto normals = ngRigPoints(indexNative(outline,"normals"));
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
    const auto [left,right] = std::minmax_element(points.begin(),points.end(),
        [](const auto& a,const auto& b) { return a[0]<b[0]; });
    const auto [top,bottom] = std::minmax_element(points.begin(),points.end(),
        [](const auto& a,const auto& b) { return a[1]<b[1]; });
    const auto band = std::min((*right)[0]-(*left)[0],(*bottom)[1]-(*top)[1])/4.;
    if (!(band>0. && pixel>0.)) return sections;
    const auto radius = std::max(pixel*2.,band);
    std::set<std::pair<long,long>> occupied;
    const auto stride = std::max(pixel,radius/8.);
    for (std::size_t i = 0; i < points.size(); ++i) {
        if (hidden[i]) continue;
        const XY p{points[i][0],points[i][1]}, n{normals[i][0],normals[i][1]};
        const std::pair cell{std::lround(p[0]/stride),std::lround(p[1]/stride)};
        if (occupied.contains(cell)) continue;
        const auto edge = toPlane(partFrame,p);
        auto normal = add(toPlane(partFrame,add(p,n)),edge,-1.);
        const auto length = std::hypot(normal[0],normal[1]);
        if (!(length>0.)) continue;
        for (auto& v : normal) v /= length;
        const Surface* surface = nullptr;
        for (const auto step : {std::min(pixel*2.,radius/3.),radius/3.,radius/2.}) {
            const auto inside = toPlane(partFrame,add(p,n,-step));
            if ((surface = carrier.surface(inside))) break;
        }
        std::vector<XYZ> samples;
        // The skirt's outside edge can migrate around the garment when it
        // turns. A panel's own alpha only determines who draws that edge.
        for (const auto* candidate : carrier.painted) {
            if (!candidate->skirt || !candidate->skirt->containsEdge(edge,normal,pixel)) continue;
            samples = candidate->skirt->crossSection(edge[1]);
            if (!samples.empty()) { surface=candidate; break; }
        }
        const auto tolerance=std::max(3.*pixel,radius*.16)*length;
        if (surface && samples.empty() && std::isfinite(surface->depth(add(edge,normal,tolerance),carrier.rear)))
            continue;
        Array pairs;
        const bool transverse = !samples.empty();
        if (transverse) {
            const auto [leftmost,rightmost]=std::ranges::minmax_element(samples,{},[](XYZ p) { return p[0]; });
            const auto exterior = normal[0]<0. ? (*leftmost)[0] : (*rightmost)[0];
            // An artwork row can end at a fold before reaching the shell side.
            if (std::abs(edge[0]-exterior)>tolerance) continue;
        }
        if (surface && samples.empty()) {
            // The support point on a round sleeve can be well inside the
            // neutral outline. Follow the continuous section beyond the
            // deformation band, which only controls how the result fades.
            const auto span=surface->chart.projectedSpan();
            const auto rigPixel=pixel*length;
            const auto pitch=std::max(rigPixel,span/160.);
            bool entered=false;
            for (auto step=-rigPixel;step<=span;step+=pitch) {
                const auto q=add(edge,normal,-step);
                const auto visible=carrier.depth(*surface,q,carrier.rear);
                const auto opposite=carrier.depth(*surface,q,!carrier.rear);
                if (!std::isfinite(visible) || !std::isfinite(opposite)) {
                    if (entered || step>radius*length) break;
                    continue;
                }
                entered=true;
                pairs.append(array({q[0],q[1],opposite,visible}));
            }
        } else if (surface) {
            for (const auto& q : samples) {
                const auto visible=surface ? surface->depth(xy(q),carrier.rear) : missing;
                if (std::isfinite(visible)) pairs.append(array({q[0],q[1],q[2],visible}));
            }
        }
        if (pairs.empty()) continue;
        occupied.insert(cell);
        Json section = Object{};
        assignNative(section,"outline",array({p[0],p[1],n[0],n[1],radius*length}));
        assignNative(section,"plane",array({edge[0],edge[1],normal[0],normal[1]}));
        if (transverse) assignNative(section,"transverse",true);
        assignNative(section,"paired_depth_samples",pairs);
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

void separateFittedSurfaces(std::map<std::uint32_t,BodyField>& fields, const PuppetRef& puppet,
        const std::shared_ptr<RigRoot>& root) {
    using Grid = nicxlive::core::nodes::GridDeformer;
    using NodeRef = std::shared_ptr<nicxlive::core::nodes::Node>;
    using commands::node::node::AddNodeCommandT;
    std::map<std::uint32_t,BodyField> separated;
    for (auto& [id,field] : fields) {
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
            auto copy=binding;
            copy.targetUuid=grid->getUUID();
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

void appendGarmentAttachments(Array& pairs,Array& layeredContacts,const std::map<std::uint32_t,BodyField>& fields,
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
        const bool hood=std::ranges::any_of(carrier.painted,[](const Surface* surface) { return surface->name=="Hood"; });
        const bool jacket=std::ranges::any_of(carrier.painted,[](const Surface* surface) {
            return surface->name.starts_with("Jacket side.") || surface->name.starts_with("Jacket body");
        });
        const bool sleeve=std::ranges::any_of(carrier.painted,[](const Surface* surface) {
            return surface->name.starts_with("Sleeve.");
        });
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
            if (!owner.starts_with("arm:")) continue;
            side=std::toupper(static_cast<unsigned char>(owner.back()));
            for (const auto& bone : rig->depthBones()) {
                if (bone->boneId.view().empty() || bone->boneId.view().back()!=side) continue;
                if (bone->boneId.view().starts_with("UpperArm."))
                    upperArm=std::array{rigPoint(bone->restHead),rigPoint(bone->restTail)};
                if (bone->boneId.view().starts_with("Forearm."))
                    wrist=rigPoint(bone->restTail);
            }
            if (!upperArm) continue;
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
        struct Contact { const Artwork* support; std::array<double,4> box; std::size_t hits; };
        std::vector<Contact> contacts;
        for (const auto& other : artwork) {
            ngRigCheckpoint(task);
            if (other.kind!=Garment::jacket || receiving.grid==other.grid) continue;
            if (sleeve && std::ranges::any_of(other.carrier->painted,[&](const Surface* surface) {
                    return surface->name.starts_with("Jacket side.") && surface->name.back()!=side;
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
            Contact contact{&other,{INFINITY,INFINITY,-INFINITY,-INFINITY},0};
            // This seam can run along a sloping shoulder or across several
            // folds. Retain its complete painted overlap with the support.
            for (std::size_t i=0;i<trial.size();++i) {
                const auto p=trial[i];
                if (!overlap[i]) continue;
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
            assignNative(pair,"source",id);
            assignNative(pair,"target",indexNative(contact.support->carrier->target,"part"));
            assignNative(pair,"matching",true);
            assignNative(pair,"seam_region",region);
            if (upperArm && wrist) {
                const auto elbow=(*upperArm)[1];
                assignNative(pair,"free_limb_span",array({elbow[0],elbow[1],(*wrist)[0],(*wrist)[1]}));
            }
            pairs.append(pair);
        }
    }
    for (const auto& rear : artwork) {
        if (rear.kind!=Garment::hood || !rear.carrier->rear) continue;
        const auto shell=std::ranges::find_if(rear.carrier->painted,[](const Surface* s) { return s->name=="Hood"; });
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

Json registerFittedBodyJoints(const fit3d::FittedBody& fit,Matrix worldToRig,
        const std::shared_ptr<RigRoot>& root,double headOffset) {
    using Vec3=nicxlive::core::math::Vec3;
    using Bone=std::shared_ptr<ext::nodes::ExDepthBone>;
    struct Joint {
        Vec3 position;
        Vec3 head,tail;
    };
    const auto bones=root->depthBones();
    std::map<Bone,Joint> joints;
    for (const auto& bone : bones) {
        auto original=bone->localTransform.translation;
        for (auto node=bone;!node->lockToRoot;) {
            node=std::dynamic_pointer_cast<ext::nodes::ExDepthBone>(node->parentPtr());
            if (!node) break;
            original=original+node->localTransform.translation;
        }
        auto position=original;
        auto head=bone->restHead;
        const auto found=fit.bodyJoints.find(bone->boneId.view());
        if (found!=fit.bodyJoints.end()) {
            const auto& p=found->second;
            position=ngTransformHomogeneousPoint(worldToRig,{float(p[0]),float(p[1]),float(p[2])});
            head=position;
        } else if (bone->boneId.view()=="Head" || bone->boneId.view()=="Neck") {
            position.z+=float(headOffset);
            head.z+=float(headOffset);
        }
        joints.emplace(bone,Joint{position,head,bone->restTail+(head-bone->restHead)});
    }
    Json evidence=Object{};
    for (const auto& bone : bones) {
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
        assignNative(evidence,bone->boneId,record);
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
                if (!projected.ready) std::this_thread::yield();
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

struct OutlineMotion {
    XY edge;
    XY offset;
    double radius;
};

XY outlineOffsetAt(XY point,std::span<const OutlineMotion> rim) {
    XY offset{};
    double total=0.,coverage=0.,coverageWeight=0.;
    for (const auto& sample : rim) {
        const auto ratio=distance(point,sample.edge)/sample.radius;
        if (ratio>=1.) continue;
        const auto taper=1.-ratio*ratio;
        const auto weight=taper*taper*taper*taper;
        offset=add(offset,sample.offset,weight);
        total+=weight;
        coverageWeight+=weight*weight;
        coverage+=weight*weight*taper*taper;
    }
    return total>0. ? add({},offset,(coverage/coverageWeight)/total) : XY{};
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
        const std::vector<bool>& pinned,std::vector<XY>& posed) {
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
    for (unsigned pass=0;pass<96;++pass) {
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

void repairWeldedBodyRoll(const Json& state,Task task,const std::set<std::uint32_t>* contactParts=nullptr,
        const SharedWeldFaces* sharedFaces=nullptr) {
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
        const auto roll=parameterByName(puppet,"Body::Roll");
        const auto yawPitch=parameterByName(puppet,"Body::Yaw-Pitch");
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
                if (sharedFaces && link.weight==1.f) continue;
                for (std::size_t i=0;i<patch.pinned.size() && i<link.indices.size();++i)
                    if (link.indices[i]>=0) patch.pinned[i]=true;
            }
            const auto& indices=part->getMesh().indices;
            for (std::size_t i=0;i+2<indices.size();i+=3)
                patch.faces.push_back({indices[i],indices[i+1],indices[i+2]});
            if (sharedFaces) {
                const auto& faces=sharedFaces->at(id);
                patch.faces.insert(patch.faces.end(),faces.begin(),faces.end());
            }
        }
        if (patches.empty()) return;

        for (unsigned r=0;r<roll->axisPoints[0].size();++r) {
            if (r==rollNeutral.x) continue;
            ngRigCheckpoint(task);
            roll->value=roll->unmapValue({roll->axisPoints[0][r],roll->axisPoints[1][0]});
            std::vector<std::vector<Pose>> samples(patches.size());
            for (const auto yaw : yawPitch->axisPoints[0]) for (const auto pitch : yawPitch->axisPoints[1]) {
                yawPitch->value=yawPitch->unmapValue({yaw,pitch});
                puppet->update();
                for (std::size_t i=0;i<patches.size();++i) samples[i].push_back(readPose(patches[i].part));
            }
            for (std::size_t i=0;i<patches.size();++i) {
                auto& patch=patches[i];
                std::vector<XY> local(patch.neutral.size());
                // A single roll key has to work with every authored yaw/pitch
                // key. Project it against the drawn triangles in those poses.
                for (unsigned pass=0;pass<12;++pass) {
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

void repairGridFolds(std::span<const std::vector<XY>> bases,std::span<const GridCorner> cells,
        std::span<const XY> rest,std::vector<XY>& offsets) {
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
            const auto deficit=minimumGridStretch-j.minimumStretch();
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
    double expansion=0.;
    for (std::size_t base=0;base<bases.size();++base) for (std::size_t i=0;i<cells.size();++i) {
        const auto& b=gradients[base][i];
        const GridGradient affine{add(b.horizontal,horizontal),add(b.vertical,vertical)};
        expansion=std::max(expansion,minimumGridStretch-affine.minimumStretch());
    }
    horizontal[0]+=expansion;
    vertical[1]+=expansion;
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

Json stabilizeFittedBodyGrids(Json state,Task task) {
    const auto fitted=get(state,"fitted_body_depth",Object{});
    const auto grids=get(fitted,"grids",Array{}).sourceArrayValue();
    if (grids.empty()) return state;
    Array repaired,torsoSupportedParts;
    task->runOnMainThread([&] {
        using Grid=nicxlive::core::nodes::GridDeformer;
        using Binding=nicxlive::core::param::DeformationParameterBinding;
        using Part=nicxlive::core::nodes::Part;
        const auto puppet=project::incActivePuppet();
        const auto yawPitch=parameterByName(puppet,"Body::Yaw-Pitch");
        const auto roll=parameterByName(puppet,"Body::Roll");
        struct SeamSample { contracts::Point2 donorPoint,receiverPoint; double distance,anchorDistance; };
        struct SeamBlend {
            std::shared_ptr<Grid> donor;
            Matrix receiverFromDonor;
            compat::Slice<double> xs,ys;
            double radius{};
            bool carriesSurface{};
            bool shoulderAttachment{};
            std::vector<SeamSample> samples;
        };
        std::map<std::uint32_t,std::uint32_t> gridByPart;
        for (const auto& t : get(state,"targets",Array{}).sourceArrayValue())
            gridByPart.emplace(uuid(indexNative(t,"part")),uuid(indexNative(t,"grid")));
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
            std::uint32_t parentBone{};
        };
        using PoseKey=std::tuple<std::uint32_t,unsigned,unsigned>;
        struct PelvisGuide {
            BoneSegment hipSpan;
            BoneSegment trunkJoin;
            double trunkSpan;
            std::map<PoseKey,std::array<XY,2>> hips;
        };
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
        std::set<std::uint32_t> segmentParts;
        std::map<std::uint32_t,std::set<std::uint32_t>> hipGrids;
        for (std::size_t pairIndex=0;pairIndex<pairs.size();++pairIndex) {
            const auto& pair=pairs[pairIndex];
            const auto source=uuid(indexNative(pair,"source")),target=uuid(indexNative(pair,"target"));
            const auto part=std::dynamic_pointer_cast<Part>(puppet->findNodeById(source));
            if (!part || std::ranges::none_of(part->weldedLinks,[&](const auto& link) {
                return link.targetUUID==target && link.weight==0.f;
            })) continue;
            segmentParts.insert(source);
            if (pairIndex<shoulderPairCount) segmentParts.insert(target);
            if (stringGet(pair,"kind","")=="hip_attachment") {
                segmentParts.insert(target);
                if (gridByPart.contains(source) && gridByPart.contains(target))
                    hipGrids[gridByPart.at(source)].insert(gridByPart.at(target));
            }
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
        std::map<std::uint32_t,PelvisGuide> pelvisGuides;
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
                const auto& first=chain.back()->restHead;
                const auto& second=chain[chain.size()-2]->restHead;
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
                const auto parent=std::dynamic_pointer_cast<Bone>(chain.back()->parentPtr());
                SegmentGuide guide{{start,end,std::min(span*.5,std::max(cell,influence))},{},
                    parent ? parent->getUUID() : 0};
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
                            const auto posedStart=posed(start),posedEnd=posed(end);
                            if (distance(posedStart,posedEnd)>1.e-6)
                                guide.endpoints.emplace(std::tuple{parameter->getUUID(),x,y},
                                    std::array{posedStart,posedEnd});
                        }
                }
                segmentGuides.emplace(owner,std::move(guide));
            }
            for (const auto& [id,attachments] : hipGrids) {
                if (attachments.size()!=2) continue;
                std::array<const SegmentGuide*,2> legs{};
                std::size_t i=0;
                for (const auto grid : attachments) {
                    const auto owner=articulatedOwners.find(grid);
                    if (owner!=articulatedOwners.end()) {
                        const auto guide=segmentGuides.find(owner->second);
                        if (guide!=segmentGuides.end()) legs[i]=&guide->second;
                    }
                    ++i;
                }
                if (!legs[0] || !legs[1] || !legs[0]->parentBone || legs[0]->parentBone!=legs[1]->parentBone)
                    continue;
                if (distance(legs[0]->frame.start,legs[1]->frame.start)<=1.e-6) continue;
                const auto bindingIndex=rig->findBindingIndex(id);
                if (bindingIndex<0) continue;
                using Bone=ext::nodes::ExDepthBone;
                const auto parent=std::dynamic_pointer_cast<Bone>(puppet->findNodeById(legs[0]->parentBone));
                if (!parent) continue;
                const auto rigToWorld=rig->transform().matrix();
                const auto root=toPlane(rigToWorld,{parent->restHead.x,parent->restHead.y});
                std::shared_ptr<Bone> spine;
                XY spineBase{};
                for (const auto bone : rig->bindings[static_cast<std::size_t>(bindingIndex)].sourceBoneUuids) {
                    const auto child=std::dynamic_pointer_cast<Bone>(puppet->findNodeById(bone));
                    if (!child || child->parentPtr()!=parent) continue;
                    const auto point=toPlane(rigToWorld,{child->restHead.x,child->restHead.y});
                    if (distance(root,point)<=1.e-6 || (spine && distance(root,point)>=distance(root,spineBase)))
                        continue;
                    spine=child;
                    spineBase=point;
                }
                if (!spine) continue;
                const BoneSegment join{root,spineBase,0.};
                const auto spineTip=toPlane(rigToWorld,{spine->restTail.x,spine->restTail.y});
                // Use the full supported spine segment. Ending at its base
                // puts the whole change of direction into the waist seam.
                const auto span=std::max(distance(root,spineBase),join.station(spineTip));
                PelvisGuide guide{{legs[0]->frame.start,legs[1]->frame.start,0.},join,span,{}};
                for (const auto& [key,first] : legs[0]->endpoints) {
                    const auto second=legs[1]->endpoints.find(key);
                    if (second!=legs[1]->endpoints.end() && distance(first[0],second->second[0])>1.e-6)
                        guide.hips.emplace(key,std::array{first[0],second->second[0]});
                }
                pelvisGuides.emplace(id,std::move(guide));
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
                if (torsoSupports.contains(id)) continue;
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
        std::map<std::uint32_t,std::vector<SeamBlend>> seams;
        for (std::size_t pairIndex=0;pairIndex<pairs.size();++pairIndex) {
            const auto& pair=pairs[pairIndex];
            const auto source=uuid(indexNative(pair,"source")),target=uuid(indexNative(pair,"target"));
            if (!gridByPart.contains(source) || !gridByPart.contains(target)) continue;
            const auto part=std::dynamic_pointer_cast<Part>(puppet->findNodeById(source));
            // The torso sets the shoulder pose. Extend that motion into
            // the arm grid before the original vertex weld is evaluated.
            const bool shoulder=pairIndex<shoulderPairCount;
            const auto receiverId=gridByPart.at(shoulder ? target : source);
            const auto donorId=gridByPart.at(shoulder ? source : target);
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
                !pair.sourceObjectRef().if_contains("free_limb_span") && !get(pair,"layer_join",false).as_bool();
            SeamBlend blend{donor,inverse(donorFromReceiver),{},{},0.,carriesSurface,shoulder,{}};
            const auto grid=receiver->getVertices(),donorVertices=donor->getVertices();
            for (std::size_t col=0;col<donor->cols();++col) blend.xs.append(donorVertices.at(col).x);
            for (std::size_t row=0;row<donor->rows();++row) blend.ys.append(donorVertices.at(row*donor->cols()).y);
            const auto cell=std::hypot((grid.at(grid.size()-1).x-grid.at(0).x)/(receiver->cols()-1),
                (grid.at(grid.size()-1).y-grid.at(0).y)/(receiver->rows()-1));
            const auto radius=std::max<double>(cell,.5*std::max(hi[0]-lo[0],hi[1]-lo[1]));
            if (radius<=0.) continue;
            blend.radius=radius;
            for (std::size_t i=0;i<grid.size();++i) {
                const auto v=grid.at(i);
                const XY p{v.x,v.y};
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
            const auto pelvis=pelvisGuides.find(id);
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
            std::vector<contracts::Point2> torsoContacts;
            std::vector<XYZ> contactDepths;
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
                            }
                        } else if (!torsoBinding || !torsoBinding->isSet(key)) {
                            smoothFittedGrid(rest,grid->cols(),offsets);
                        }
                        if (segment && !support) if (const auto pose=segment->endpoints.find(poseKey);
                            pose!=segment->endpoints.end()) {
                            const auto length=distance(segment->frame.start,segment->frame.end);
                            const auto radius=segment->frame.jointRadius;
                            auto [start,end]=pose->second;
                            for (const auto& [seam,driver] : drivers) {
                                if (!seam->shoulderAttachment || !driver->isSet(key)) continue;
                                const auto donorToWorld=toWorld*seam->receiverFromDonor;
                                const auto joint=toPlane(inverse(donorToWorld),segment->frame.start);
                                compat::Slice<contracts::Point2> donorOffsets;
                                for (const auto motion : driver->getValue(key).vertexOffsets)
                                    donorOffsets.append(contracts::Point2{motion.x,motion.y});
                                const auto d=controls_detail::gridSample(
                                    donorOffsets,seam->xs,seam->ys,{joint[0],joint[1]});
                                // Keep the upper arm on one axis between the
                                // torso's shoulder and the projected elbow.
                                const auto shoulder=toPlane(donorToWorld,add(joint,{d[0],d[1]}));
                                if (distance(shoulder,end)>1.e-6) start=shoulder;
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
                        if (pelvis!=pelvisGuides.end()) {
                            const auto& guide=pelvis->second;
                            if (const auto pose=guide.hips.find(poseKey);pose!=guide.hips.end()) {
                                for (std::size_t i=0;i<offsets.size();++i) {
                                    const auto p=toPlane(toWorld,rest[i]);
                                    const auto gain=jointFade(1.-guide.trunkJoin.station(p)/guide.trunkSpan);
                                    const auto q=guide.hipSpan.transport(p,pose->second[0],pose->second[1]);
                                    const auto motion=add(toPlane(fromWorld,q),rest[i],-1.);
                                    offsets[i]=add(offsets[i],add(motion,offsets[i],-1.),gain);
                                }
                            }
                        }
                        if (torsoBinding && torsoBinding->isSet(key)) {
                            compat::Slice<contracts::Point2> donorOffsets;
                            for (const auto motion : torsoBinding->getValue(key).vertexOffsets)
                                donorOffsets.append(contracts::Point2{motion.x,motion.y});
                            auto& depth=rig->bindings[static_cast<std::size_t>(rig->findBindingIndex(id))];
                            const auto source=depth.sourceSetting(depth.sourceBoneUuids[0]);
                            commands::depth::bone::DepthBoneGpuOffsetPacket packet;
                            compat::RetainedStringSlice error;
                            enforceNativeLazy(commands::depth::bone::ngBuildDepthBoneGpuOffsetPacket(
                                rig,&depth,grid,parameter,{x,y},packet,error,false,false),
                                [&] { return nativeText({error.view()}); },__LINE__);
                            const auto projected=projectContourSamples(packet,contactDepths,toWorld,
                                source.depthScale,source.depthOffset*packet.worldScale,task);
                            const auto origin=toPlane(fromTorso,{});
                            std::vector<XY> shared;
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
                            // The arm already follows the shoulder joint, so
                            // its remaining seam correction stays at the joint.
                            const auto radius=seam->shoulderAttachment ? seam->radius :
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
                        const auto bases=std::span<const std::vector<XY>>(rolled).first(
                            parameter==roll ? 1 : rolled.size());
                        repairGridFolds(bases,constraints,rest,offsets);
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
    assignNative(state,"torso_supported_parts",torsoSupportedParts);
    return state;
}

Json applyFittedBodyDepth(Json state, Json program, Task task) {
    if (stringGet(state,"kind","humanoid")!="humanoid") return state;
    compat::Slice<std::uint8_t> bytes;
    task->runOnMainThread([&] {
        bytes = compat::Slice<std::uint8_t>(io::ngWriteProjectPuppetMemory(*project::incActivePuppet()));
    });
    Json report = Object{};
    fit3d::FittedBody fitted;
    try {
        fitted = native::ngRigFitBody3d({bytes.data(),bytes.size()},fit3d::ngM40GarmentLibrary());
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
    const auto rigToArtwork = inverse(worldToRig);
    std::optional<XYZ> neckContact;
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
        if (mesh.name=="Neck") {
            const auto center=ngRigNumbers(get(metadata,"head_section_center",Array{}));
            if (center.size()==3) neckContact=XYZ{center[0],center[1],center[2]};
        }
        surfaces.emplace_back(mesh,metadata,std::move(points),rigToArtwork);
    }

    std::map<std::uint32_t,Json> materials;
    for (auto material : indexNative(state,"materials").sourceArrayValue())
        materials.emplace(uuid(indexNative(material,"uuid")),material);
    std::map<std::uint32_t,BodyField> fields;
    std::set<std::uint32_t> excluded;
    auto targets = indexNative(state,"targets").sourceArrayValue();
    for (const auto& target : targets) {
        const auto part = uuid(indexNative(target,"part")), grid = uuid(indexNative(target,"grid"));
        if (!task->acceptsTarget(part)) excluded.insert(grid);
        if (stringGet(target,"owner","")=="head") continue;
        if (const auto m = materials.find(part); m!=materials.end())
            fields[grid].carriers.push_back(carrierFor(target,m->second,surfaces));
    }
    for (const auto id : excluded) fields.erase(id);
    Matrix puppetToRig;
    task->runOnMainThread([&] {
        puppetToRig = worldToRig*project::incActivePuppet()->root->transform().matrix();
    });
    Array applied;
    Json fittedJoints=Object{};
    Json surfaceParents=Object{};
    const auto scale = ngRigNumber(indexNative(program,"native_depth_scale"));
    double headOffset=0.;
    if (!task->targetScope() && neckContact) {
        const auto contact=ngRigNumbers(get(program,"head_neck_contact",Array{}));
        if (contact.size()==3) {
            const auto current=ngTransformHomogeneousPoint(puppetToRig,
                {float(contact[0]),float(contact[1]),float(contact[2])});
            const auto fittedContact=ngTransformHomogeneousPoint(worldToRig,
                {float((*neckContact)[0]),float((*neckContact)[1]),float((*neckContact)[2])});
            headOffset=fittedContact.z-current.z;
        }
    }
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
            fittedJoints=registerFittedBodyJoints(fitted,worldToRig,root,headOffset);
        separateFittedSurfaces(fields,puppet,root);
        std::set<std::uint32_t> sharedGarments;
        if (!task->targetScope()) {
            sharedGarments=shareFittedSurfaceGrids(fields,puppet,root,sharedSourceGrids);
            surfaceParents=isolateFittedSurfaceGrids(fields,puppet);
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
            const auto transform = worldToRig*grid->transform().matrix();
            const auto nx = grid->cols();
            const auto setting = binding.sourceSetting(binding.sourceBoneUuids[0]);
            const auto vertices = grid->getVertices();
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
        if (!task->targetScope()) appendGarmentAttachments(surfacePairs,layeredContacts,fields,puppet,root,puppetToRig,task);
        if (headOffset==0.) return;
        for (const auto& target : targets) {
            if (stringGet(target,"owner","")!="head") continue;
            const auto id=uuid(indexNative(target,"grid"));
            if (written.contains(id)) continue;
            const auto grid=gridNode(puppet,id);
            const auto transform=worldToRig*grid->transform().matrix();
            const auto binding=root->bindings[static_cast<std::size_t>(root->findBindingIndex(id))];
            const auto setting=binding.sourceSetting(binding.sourceBoneUuids[0]);
            const auto origin=ngTransformHomogeneousPoint(transform,{0.f,0.f,0.f});
            const auto unit=ngTransformHomogeneousPoint(transform,{0.f,0.f,1.f}).z-origin.z;
            const auto shift=headOffset/(unit*scale*setting.depthScale);
            auto raw=std::dynamic_pointer_cast<ext::nodes::DepthMappedNode>(grid)->copyDepths();
            Array values, modelDepth;
            const auto vertices=grid->getVertices();
            for (std::size_t i=0;i<raw.size();++i) {
                raw[i]=float(raw[i]+shift);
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
    std::map<std::uint32_t,Json> sectionsByPart;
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
        if (carrier.sharesTrunkProjection || neckOnTrunk) trunkContacts.insert(part);
        const auto sections = !carrier.sharesTrunkProjection &&
            carrier.material.sourceObjectRef().if_contains("alpha_runs_32") ?
            contourSections(carrier,puppetToRig,materials,task) : Json(Array{});
        sectionsByPart.emplace(part,sections);
    }
    std::set<std::uint32_t> gridsWithContours;
    for (const auto& [part,sections] : sectionsByPart)
        if (!sections.sourceArrayValue().empty()) gridsWithContours.insert(gridsByPart.at(part));
    for (const auto& [part,sections] : sectionsByPart) {
        const auto grid=gridsByPart.at(part);
        const auto trunk=trunkByGrid.find(grid);
        const bool followsTrunk=trunk!=trunkByGrid.end() && trunkContacts.contains(part);
        if (!gridsWithContours.contains(grid) && !followsTrunk) {
            unavailable.append(part);
            continue;
        }
        Json contour = Object{};
        assignNative(contour,"grid",grid);
        assignNative(contour,"part",part);
        assignNative(contour,"sections",sections);
        if (followsTrunk) assignNative(contour,"contact_surface",trunk->second);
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
    assignNative(state,"fitted_garment_layer_contacts",layeredContacts);
    const auto modelId=framework::Text(std::to_string(uuid(indexNative(state,"rootId"))));
    framework::AutoRigTargetAssociations attachments{modelId,{}};
    for (const auto& pair : surfacePairs) {
        if (stringGet(pair,"kind","")!="garment_attachment") continue;
        const auto src=uuid(indexNative(pair,"source")),dst=uuid(indexNative(pair,"target"));
        const auto unit=framework::Text(std::string(modelId.view())+"/garment/attachment/"+
            std::to_string(src)+"/"+std::to_string(dst));
        attachments.members.push_back({"garment/attachment",unit,src});
        attachments.members.push_back({"garment/attachment",unit,dst});
    }
    task->publishEvidence("target-associations",std::move(attachments));
    assignNative(state,"fitted_body_outlines",outlines);
    assignNative(state,"fitted_body_joints",fittedJoints);
    assignNative(state,"fitted_surface_parents",surfaceParents);
    assignNative(state,"head_fitted_depth_offset",headOffset);
    assignNative(report,"grids",applied);
    assignNative(report,"attachment_surfaces",attachmentSurfaces);
    assignNative(report,"contour_parts",outlines.size());
    assignNative(report,"unavailable_contours",unavailable);
    assignNative(state,"fitted_body_depth",report);
    return state;
}

namespace {
std::set<std::uint32_t> smoothWeldedGarmentContours(const Json& state,const Array& authored,Task task,
        bool layerJoins=false) {
    using Part=nicxlive::core::nodes::Part;
    using Binding=nicxlive::core::param::DeformationParameterBinding;
    using Link=nicxlive::core::nodes::WeldingLink;
    std::set<std::uint32_t> corrected;
    SharedWeldFaces sharedFaces;
    task->runOnMainThread([&] {
        const auto puppet=project::incActivePuppet();
        const auto yawPitch=parameterByName(puppet,"Body::Yaw-Pitch"), roll=parameterByName(puppet,"Body::Roll");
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
            std::optional<std::array<XY,2>> freeLimbSpan;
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
                get(pair,"same_grid_contact",false).as_bool() ||
                get(pair,"layer_join",false).as_bool()!=layerJoins) continue;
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
            if (const auto span=pair.sourceObjectRef().if_contains("free_limb_span")) {
                const auto p=ngRigNumbers(*span);
                const auto matrix=puppet->root->transform().matrix();
                receiving.freeLimbSpan=std::array{toPlane(matrix,{p[0],p[1]}),toPlane(matrix,{p[2],p[3]})};
            }
            surfaces[peer].part=support;
            if (editable(peer)) {
                auto& faces=sharedFaces[peer];
                const auto& indices=part->getMesh().indices;
                for (std::size_t i=0;i+2<indices.size();i+=3) {
                    const auto a=link->indices[indices[i]],b=link->indices[indices[i+1]],c=link->indices[indices[i+2]];
                    if (a>=0 && b>=0 && c>=0) faces.push_back({std::size_t(a),std::size_t(b),std::size_t(c)});
                }
            }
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
                            if (layer.freeLimbSpan) {
                                const auto [elbow,wrist]=*layer.freeLimbSpan;
                                const auto forearm=add(wrist,elbow,-1.);
                                const auto length=dot(forearm,forearm);
                                if (length>0.) {
                                    const auto gain=1.-jointFade(dot(add(p,elbow,-1.),forearm)/length);
                                    target[i]=add(posed[i],add(target[i],posed[i],-1.),gain);
                                }
                            }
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
                if (!layer.supports.empty()) corrected.insert(id);
            }
        }
        puppet->update();
    });
    std::set<std::uint32_t> supports;
    for (const auto& [id,faces] : sharedFaces) supports.insert(id);
    repairWeldedBodyRoll(state,task,&supports,&sharedFaces);
    return corrected;
}

std::set<std::uint32_t> alignFittedTrunkContacts(const Array& outlines,const Array& authored,Task task) {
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
    };
    std::set<std::uint32_t> rollParts;
    task->runOnMainThread([&] {
        const auto puppet=project::incActivePuppet();
        const auto yawPitch=parameterByName(puppet,"Body::Yaw-Pitch");
        const auto roll=parameterByName(puppet,"Body::Roll");
        if (!yawPitch || !roll) return;
        yawPitch->value=yawPitch->defaults;
        roll->value=roll->defaults;
        puppet->update();
        std::vector<Layer> layers;
        for (const auto& outline : outlines) {
            const auto* parent=outline.sourceObjectRef().if_contains("contact_surface");
            if (!parent) continue;
            ngRigCheckpoint(task);
            const auto id=uuid(indexNative(outline,"part"));
            if (!task->acceptsTarget(id)) continue;
            const auto part=std::dynamic_pointer_cast<Part>(puppet->findNodeById(id));
            const auto body=std::dynamic_pointer_cast<Part>(puppet->findNodeById(uuid(*parent)));
            if (!body || !part) continue;
            const auto rest=read(part), surface=read(body);
            const auto surfaceFaces=facesOf(body);
            const auto painted=ngRigNumbers(get(outline,"painted_contact",Array{}));
            const auto toRoot=inverse(puppet->root->transform().matrix());
            auto& layer=layers.emplace_back(Layer{part,body,rest,facesOf(part),
                std::vector<std::optional<Sample>>(rest.points.size()),
                std::vector<bool>(rest.points.size()),false,
                std::ranges::any_of(authored,[&](const Json& value) { return uuid(value)==id; }),
                get(outline,"coherent_attachment",false).as_bool()});
            for (auto node=part->parentPtr();node;node=node->parentPtr())
                if (const auto grid=std::dynamic_pointer_cast<Grid>(node)) layer.dynamic|=grid->dynamic;
            for (const auto& link : part->weldedLinks)
                for (std::size_t i=0;i<layer.pinned.size() && i<link.indices.size();++i)
                    layer.pinned[i]=layer.pinned[i] || link.indices[i]>=0;
            std::vector<double> localSpan(rest.points.size());
            if (painted.size()==4) for (const auto& face : layer.faces) for (std::size_t k=0;k<3;++k) {
                const auto a=face[k],b=face[(k+1)%3];
                const auto edge=distance(rest.points[a],rest.points[b]);
                localSpan[a]=std::max(localSpan[a],edge);
                localSpan[b]=std::max(localSpan[b],edge);
            }
            for (std::size_t i=0;i<rest.points.size();++i) {
                if (layer.pinned[i]) continue;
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
        }
        if (layers.empty()) return;
        for (const auto& parameter : {yawPitch,roll}) {
            const auto neutral=parameter->findClosestKeypoint(parameter->defaults);
            const auto nx=parameter->axisPoints[0].size(),ny=parameter->axisPoints[1].size();
            std::set<std::uint32_t> locked;
            std::map<std::uint32_t,std::vector<compat::Slice<float>>> keys;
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
                    const auto id=layer.body->getUUID();
                    if (!bodies.contains(id)) bodies.emplace(id,read(layer.body));
                    const auto& body=bodies.at(id).points;
                    const auto posed=read(layer.part);
                    auto target=posed.points;
                    std::vector<std::pair<std::size_t,XY>> anchors;
                    for (std::size_t i=0;i<target.size();++i) if (const auto& sample=layer.contacts[i]) {
                        auto surface=sample->extrapolation;
                        for (std::size_t k=0;k<3;++k)
                            surface=add(surface,body[sample->triangle[k]],sample->weights[k]);
                        target[i]=add(target[i],add(surface,target[i],-1.),sample->gain);
                        if (layer.coherent && sample->gain==1. && sample->extrapolation==XY{})
                            anchors.emplace_back(i,surface);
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
                    if (std::ranges::equal(target,posed.points)) continue;
                    const auto binding=std::dynamic_pointer_cast<Binding>(parameter->getBinding(layer.part,"deform"));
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
                    auto& poses=keys.try_emplace(layer.part->getUUID(),nx*ny).first->second;
                    poses[x*ny+y]=std::move(values);
                }
            }
            parameter->value=parameter->defaults;
            puppet->update();
            for (const auto& layer : layers) {
                const auto found=keys.find(layer.part->getUUID());
                if (found==keys.end()) continue;
                if (parameter==roll) rollParts.insert(layer.part->getUUID());
                const auto binding=parameter->getBinding(layer.part,"deform");
                const compat::Slice<float> zero(std::vector<float>(layer.rest.points.size()*2));
                const auto context=editorContext({layer.part});
                context->parameters({parameter});context->hasExplicitKeyPoint(true);
                for (unsigned x=0;x<nx;++x) for (unsigned y=0;y<ny;++y) {
                    const compat::Vec2u key{x,y};
                    const auto& values=found->second[x*ny+y];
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
}

Json applyFittedBodyContours(Json state, Task task) {
    const auto outlines=get(state,"fitted_body_outlines",Array{}).sourceArrayValue();
    if (outlines.empty()) {
        repairWeldedBodyRoll(state,task);
        return state;
    }
    Array applied, authored, zeroResidual;
    std::set<std::uint32_t> adjustedShoulders;
    task->runOnMainThread([&] {
        const auto puppet = project::incActivePuppet();
        const auto root = std::dynamic_pointer_cast<RigRoot>(puppet->findNodeById(uuid(indexNative(state,"rigRoot"))));
        const auto parameter = parameterByName(puppet,"Body::Yaw-Pitch");
        const auto neutral = parameter->findClosestKeypoint(parameter->defaults);
        const auto rigToWorld = root->transform().matrix();
        const auto worldToRig = inverse(rigToWorld);
        using Key = std::pair<unsigned,unsigned>;
        const auto nx = parameter->axisPoints[0].size(), ny = parameter->axisPoints[1].size();
        struct PartPose {
            std::vector<XY> points;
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
        // Record the actual inherited artwork before adding any residual keys.
        for (unsigned x=0; x<nx; ++x) for (unsigned y=0; y<ny; ++y) {
            ngRigCheckpoint(task);
            parameter->value = parameter->unmapValue({parameter->axisPoints[0][x],parameter->axisPoints[1][y]});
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
        std::map<std::pair<std::uint32_t,Key>,std::vector<OutlineMotion>> motions;
        struct PartContour {
            std::shared_ptr<nicxlive::core::nodes::Part> part;
            std::uint32_t grid;
            std::vector<XY> local;
            std::vector<std::array<std::size_t,3>> faces;
            std::vector<bool> pinned;
            bool dynamic;
            std::vector<double> shoulderDistances;
            double shoulderSpan{};
        };
        std::map<std::uint32_t,std::set<std::uint32_t>> shoulderPartners;
        for (const auto& pair : get(state,"shoulder_pairs",Array{}).sourceArrayValue()) {
            const auto source=uuid(indexNative(pair,"source")), target=uuid(indexNative(pair,"target"));
            shoulderPartners[source].insert(target);
            shoulderPartners[target].insert(source);
        }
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
            for (const auto& link : part->weldedLinks)
                for (std::size_t v=0; v<link.indices.size() && v<pinned.size(); ++v)
                    if (link.indices[v]>=0) pinned[v]=true;
            std::vector<std::array<std::size_t,3>> faces;
            for (const auto& triangle : triangles.sourceArrayValue()) {
                const auto indices = ngRigNumbers(triangle);
                faces.push_back({std::size_t(indices[0]),std::size_t(indices[1]),std::size_t(indices[2])});
            }
            struct Section {
                XY edge,normal;
                double radius;
                std::size_t firstSample{},sampleEnd{};
                std::optional<std::array<std::size_t,3>> triangle;
                bool transverse;
            };
            std::vector<Section> local;
            std::vector<XYZ> samples;
            for (const auto& record : sections) {
                const auto p=ngRigNumbers(indexNative(record,"outline"));
                const auto q=ngRigNumbers(indexNative(record,"plane"));
                auto& section=local.emplace_back(Section{
                    {q[0],q[1]},{q[2],q[3]},p[4],samples.size(),samples.size(),{},
                    get(record,"transverse",false).as_bool()});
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
                    }
                }
                for (const auto& sample : indexNative(record,"paired_depth_samples").sourceArrayValue()) {
                    const auto v = ngRigNumbers(sample);
                    samples.push_back({v[0],v[1],v[2]});
                    samples.push_back({v[0],v[1],v[3]});
                }
                section.sampleEnd=samples.size();
            }
            const auto carrier=gridNode(puppet,grid);
            bool dynamicGrid=false;
            for (auto parent=part->parentPtr();parent && parent!=root;parent=parent->parentPtr())
                if (const auto ancestor=std::dynamic_pointer_cast<nicxlive::core::nodes::GridDeformer>(parent))
                    dynamicGrid|=ancestor->dynamic;
            const auto bindingIndex=root->findBindingIndex(grid);
            enforceNative(bindingIndex>=0,"Contour grid is missing its depth binding",__LINE__);
            auto& depthBinding=root->bindings[static_cast<std::size_t>(bindingIndex)];
            const auto source=depthBinding.sourceSetting(depthBinding.sourceBoneUuids[0]);
            auto& input=parts.emplace_back(PartContour{
                part,grid,std::move(restMesh),std::move(faces),std::move(pinned),dynamicGrid,{}});
            if (const auto partners=shoulderPartners.find(id);partners!=shoulderPartners.end()) {
                std::vector<XY> anchors;
                std::vector<bool> shoulder(rest.size());
                for (const auto& link : part->weldedLinks) {
                    if (!partners->second.contains(link.targetUUID)) continue;
                    for (std::size_t i=0;i<rest.size() && i<link.indices.size();++i) {
                        if (link.indices[i]<0 || shoulder[i]) continue;
                        shoulder[i]=true;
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
            if (samples.empty()) continue;
            for (unsigned x=0;x<nx;++x) for (unsigned y=0;y<ny;++y) {
                    const compat::Vec2u key{x,y};
                    if (x==neutral.x && y==neutral.y) continue;
                    auto [packet,inserted]=packets.try_emplace({grid,Key{x,y}});
                    if (inserted) {
                        compat::RetainedStringSlice error;
                        enforceNativeLazy(commands::depth::bone::ngBuildDepthBoneGpuOffsetPacket(
                            root,&depthBinding,carrier,
                            parameter,key,packet->second,error,false,false),
                            [&] { return nativeText({error.view()}); },__LINE__);
                    }
                    const auto projected=projectContourSamples(packet->second,samples,
                        gridFrames.at(grid)[x*ny+y],source.depthScale,source.depthOffset*packet->second.worldScale,task);
                    auto& rim=motions[{grid,Key{x,y}}];
                    const auto& pose=poses[x*ny+y];
                    for (std::size_t i=0;i<local.size();++i) {
                        const auto& s = local[i];
                        if (!s.triangle) continue;
                        const auto [a,b,c] = *s.triangle;
                        const auto& posedVertices=pose.points;
                        const auto u=add(rest[b],rest[a],-1.), v=add(rest[c],rest[a],-1.);
                        const auto U=add(posedVertices[b],posedVertices[a],-1.),
                                   V=add(posedVertices[c],posedVertices[a],-1.);
                        const auto det=u[0]*v[1]-u[1]*v[0];
                        const auto j00=(U[0]*v[1]-V[0]*u[1])/det, j01=(V[0]*u[0]-U[0]*v[0])/det;
                        const auto j10=(U[1]*v[1]-V[1]*u[1])/det, j11=(V[1]*u[0]-U[1]*v[0])/det;
                        const auto posedDet=j00*j11-j01*j10;
                        if (posedDet <= 1.e-4) continue;
                        // The transverse axis comes from the fitted shell.
                        // Each panel uses the same direction through its joins.
                        const XY normal = s.transverse ?
                            add({},XY{j00,j10},std::copysign(1.,s.normal[0])) :
                            XY{j11*s.normal[0]-j10*s.normal[1],j00*s.normal[1]-j01*s.normal[0]};
                        const auto norm = std::hypot(normal[0],normal[1]);
                        if (norm<1.e-8) continue;
                        const XY n{normal[0]/norm,normal[1]/norm};
                        // These paired samples use the exact skinning of the carrier.
                        // The already visible sheet is projected too, so its movement
                        // cannot itself generate a contour correction.
                        double painted=-std::numeric_limits<double>::infinity(), recovered=painted;
                        for (std::size_t j=s.firstSample;j<s.sampleEnd;j+=2) {
                            recovered=std::max(recovered,dot(projected[j],n));
                            painted=std::max(painted,dot(projected[j+1],n));
                        }
                        const auto grow=std::max(0.,recovered-painted);
                        rim.push_back({s.edge,add({},n,grow),std::max(s.radius,2.*grow)});
                    }
            }
        }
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
            for (unsigned x=0;x<nx;++x) for (unsigned y=0;y<ny;++y) {
                    const compat::Vec2u key{x,y};
                if (x==neutral.x && y==neutral.y) continue;
                    const auto sample=motions.find({input.grid,Key{x,y}});
                    const auto& pose=poses[x*ny+y];
                    const auto rigToPart=input.dynamic ? neutralPose.rigToPart : pose.rigToPart;
                    const auto origin=toPlane(rigToPart,{});
                auto targets=pose.points;
                if (sample!=motions.end()) for (std::size_t i=0;i<targets.size();++i) {
                    if (input.pinned[i]) continue;
                    const auto offset=outlineOffsetAt(neutralPose.points[i],sample->second);
                    double gain=1.;
                    if (!input.shoulderDistances.empty()) {
                        // The paired vertices retain their exact weld. Taper the
                        // contour residual across the adjoining mesh triangles.
                        const auto width=2.*std::max(input.shoulderSpan,std::hypot(offset[0],offset[1]));
                        gain=jointFade(input.shoulderDistances[i]/width);
                    }
                    targets[i]=add(targets[i],offset,gain);
                }
                repairProjectedPart(neutralPose.points,input.faces,input.pinned,targets);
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
                applied.append(objectEvidence({{stringLiteralEvidence("part"),id},{stringLiteralEvidence("keys"),changed}}));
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
    repairWeldedBodyRoll(state,task);
    repairWeldedBodyRoll(state,task,&adjustedShoulders);
    const auto contactParts=alignFittedTrunkContacts(outlines,authored,task);
    repairWeldedBodyRoll(state,task,&contactParts);
    const auto garmentParts=smoothWeldedGarmentContours(state,authored,task);
    repairWeldedBodyRoll(state,task,&garmentParts);
    const auto joinedParts=smoothWeldedGarmentContours(state,authored,task,true);
    repairWeldedBodyRoll(state,task,&joinedParts);
    const auto layeredContacts=get(state,"fitted_garment_layer_contacts",Array{}).sourceArrayValue();
    const auto layerParts=alignFittedTrunkContacts(layeredContacts,authored,task);
    repairWeldedBodyRoll(state,task,&layerParts);
    return state;
}
}
