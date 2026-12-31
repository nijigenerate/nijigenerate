#include "arm.hpp"
#include "chest.hpp"
#include "layers.hpp"
#include "roles.hpp"
#include "skirt.hpp"
#include "foot_embedded.hpp"
#include "hand_embedded.hpp"
#include "torso_embedded.hpp"

#include <nijigenerate/core/processing_checkpoint.hpp>
#include <nijigenerate/ext/nodes/standard_depth_slot.hpp>
#include <boost/json.hpp>
#include <numbers>
#include <set>
#include <stdexcept>

namespace nijigenerate::autorig::fit3d {
namespace detail {
namespace {
constexpr double contourAlpha=.40+.5/255.;
constexpr std::string_view facePart="Face | fitted standard head";
using Surfaces=std::map<std::string,Surface,std::less<>>;
using Garments=std::map<std::string,GarmentBase,std::less<>>;

boost::json::object sectionTemplate(std::span<const std::string_view> chunks) {
    std::string json;
    for (const auto chunk : chunks) json+=chunk;
    return boost::json::parse(json).as_object();
}

const boost::json::object& sectionOperator(const boost::json::object& spec) {
    return spec.at("geometry").as_object().at("operators").as_array().front().as_object();
}

std::vector<XY> depthProfile(const boost::json::object& spec) {
    std::vector<XY> result;
    for (const auto& pair : sectionOperator(spec).at("depth_profile").as_array())
        result.push_back({pair.as_array().at(0).to_number<double>(),pair.as_array().at(1).to_number<double>()});
    return result;
}

AxialSection torsoChart(MaskPtr mask,const Joints& joints) {
    constexpr std::array profileWidth{XY{0.,.65},XY{.22,1.},XY{.5,.83},XY{.82,.71},XY{1.,.85}};
    static const auto spec=sectionTemplate(torsoTemplateChunks);
    const auto& op=sectionOperator(spec);
    const auto w=double(mask->image.width),h=double(mask->image.height);
    const auto rows=linspace(mask->box[1]+.008*h,mask->box[3]-.008*h,45);
    const auto neck=joints.at("Neck"),pelvis=joints.at("Pelvis");
    std::vector<double> x,r,z;
    for (std::size_t i=0;i<rows.size();++i) {
        const auto t=i/double(rows.size()-1);
        x.push_back(interpolate(rows[i],std::array{neck[1],pelvis[1]},std::array{neck[0],pelvis[0]}));
        r.push_back(.47*w*profile(t,profileWidth));
        z.push_back(-.055*w*std::sin(std::numbers::pi*t));
    }
    double depth=0.;
    for (const auto& parameter : spec.at("tunables").as_array()) {
        const auto& item=parameter.as_object();
        if (item.at("id")==op.at("depth")) depth=w*item.at("default").to_number<double>();
    }
    auto front=depthProfile(spec),back=front;
    for (auto& p : back) p[1]*=.79;
    return fitAxial("Torso guide",mask,rows,x,r,z,{std::move(front),std::move(back)},
        "torso",std::vector<double>(rows.size(),depth)).section;
}

std::vector<MeshView> meshViews(Surfaces& parts,std::initializer_list<std::string> names) {
    std::vector<MeshView> result;
    for (const auto& name : names) {
        const auto& part=parts.at(name);
        result.push_back({part.points,part.faces});
    }
    return result;
}

std::vector<double> coordinates(std::span<const XYZ> points,int axis) {
    std::vector<double> result;
    for (const auto& p : points) result.push_back(p[axis]);
    return result;
}

double span(std::span<const XYZ> coordinates,int axis) {
    const auto [a,b]=std::minmax_element(coordinates.begin(),coordinates.end(),
        [=](const XYZ& l,const XYZ& r){return l[axis]<r[axis];});
    return (*b)[axis]-(*a)[axis];
}

Garments readGarments(std::string_view data) {
    const auto parsed=boost::json::parse(data);
    const auto& doc=parsed.as_object();
    if (doc.at("format").as_string()!="m40-common-garment-base/1" ||
        doc.at("outline_samples").to_number<std::size_t>()!=GarmentRows ||
        doc.at("panel_columns").to_number<std::size_t>()!=GarmentAcross ||
        doc.at("panel_topology_sha256").as_string()!=panelTopologyId())
        throw std::invalid_argument("Incompatible shared garment base");
    Garments result;
    for (const auto& item : doc.at("groups").as_object()) {
        const auto& value=item.value().as_object();
        auto& base=result[std::string(item.key())];
        base.group=item.key();
        for (std::size_t side=0;side<2;++side) {
            const auto& profile=value.at(side?"right_fraction":"left_fraction").as_array();
            if (profile.size()!=GarmentRows) throw std::invalid_argument("Invalid garment base profile");
            for (std::size_t i=0;i<GarmentRows;++i)
                (side?base.right:base.left)[i]=profile[i].to_number<double>();
        }
        for (const auto& example : value.at("samples").as_array()) base.examples.emplace_back(example.as_string());
    }
    return result;
}

std::string inferGarmentLibrary(const Template& stock,std::span<const GarmentTrainingModel> examples) {
    std::map<std::string,std::vector<GarmentExample>,std::less<>> groups;
    for (const auto* group : {"sleeve","bodice","skirt","drape","cuff","ear","tail"}) groups[group];
    for (const auto& example : examples) {
        const auto art=resolveRoles(stock,readNeutralModel(example.inx,example.artwork));
        const auto observe=[&](std::string_view group,std::string_view role,MaskPtr mask,char side=0) {
            if (!mask) return;
            auto label=std::string(example.name)+":"+std::string(role);
            if (side) { label+=':'; label+=side; }
            groups.at(std::string(group)).push_back({std::move(label),std::move(mask),side=='R'});
        };
        const auto panel=[&](const std::string& name) {
            const auto found=art.panels.find(name);
            return found==art.panels.end()?MaskPtr{}:found->second;
        };
        for (std::size_t i=0;i<2;++i) {
            const auto side=i?'R':'L';
            const auto suffix=std::string(".")+side;
            observe("sleeve","sleeve",art.sleeves[i],side);
            observe("cuff","foot",art.feet[i],side);
            observe("drape","train",panel("Side skirt panel and train"+suffix),side);
            observe("drape","skirtTrim",panel("Skirt side ornament"+suffix),side);
            observe("drape","jacket",panel("Jacket side"+suffix),side);
            observe("ear","ear",panel("Animal ear"+suffix),side);
        }
        observe("bodice","chest",art.chest);
        observe("bodice","chestTrim",art.chestTrim);
        observe("bodice","neckTrim",art.neckTrim);
        if (!art.trunk.torso) observe("bodice","torso",art.torso);
        observe("drape","backCloth",art.rearSkirt);
        observe("drape","hoodFront",panel("Hood front"));
        observe("drape","hoodBack",panel("Hood back"));
        observe("tail","tail",panel("Tail fitted volume"));
        if (const auto hem=art.hem?art.hem:art.skirt)
            observe(skirtKind(*hem).first,art.hem?"skirtHem":"skirt",hem);
    }
    const auto fractions=[](const GarmentStations& stations) {
        boost::json::array values;
        for (const auto fraction : stations) values.emplace_back(fraction);
        return values;
    };
    boost::json::object library;
    for (const auto& [group,samples] : groups) {
        const auto base=inferGarment(group,samples);
        boost::json::array names;
        for (const auto& name : base.examples) names.emplace_back(name);
        library[group]=boost::json::object{{"left_fraction",fractions(base.left)},
            {"right_fraction",fractions(base.right)},{"samples",std::move(names)}};
    }
    return boost::json::serialize(boost::json::object{{"format","m40-common-garment-base/1"},
        {"outline_samples",GarmentRows},{"panel_columns",GarmentAcross},
        {"panel_topology_sha256",panelTopologyId()},{"groups",std::move(library)}});
}

Image faceArtwork(const NeutralModel& model,const Mask& face,RGB color) {
    if (model.composite.width) return crop(model.composite,face.box);
    std::vector<const NeutralLayer*> drawn;
    for (const auto& layer : model.layers) if (layer.active) drawn.push_back(&layer);
    std::stable_sort(drawn.begin(),drawn.end(),[](const auto* a,const auto* b){return a->order>b->order;});
    auto image=solidImage(face.image.width,face.image.height,{color[0],color[1],color[2],255});
    for (const auto* layer : drawn) {
        const auto& mask=*layer->mask;
        const std::array box{std::max(face.box[0],mask.box[0]),std::max(face.box[1],mask.box[1]),
            std::min(face.box[2],mask.box[2]),std::min(face.box[3],mask.box[3])};
        if (box[0]>=box[2] || box[1]>=box[3]) continue;
        const auto section=crop(mask,box);
        composite(image,section->image,box[0]-face.box[0],box[1]-face.box[1]);
    }
    return image;
}

std::pair<Surface,Surface> fitHead(const Template& stock,const M40TemplateFit& fitter,
    const NeutralModel& model,const TrunkRegistration& trunk,const FittingRoles& art,
    const FaceMesh* adjustedHead,RGB color,const XYZ* headAxis) {
    Surface guide;
    guide.mask=art.face;
    guide.zone="head";
    const auto& reference=stock.parts.at(std::string(facePart));
    const auto& neck=stock.parts.at("Neck");
    const auto original=fitter.makeSurface(facePart,std::string(facePart),reference.vertices,guide);
    FaceMesh head;
    if (adjustedHead) head=*adjustedHead;
    else {
        head.points=original.points;
        for (std::size_t i=0;i<original.faces.size();++i)
            head.faces[!original.textured[i]].push_back(original.faces[i]);
        head.artwork=faceArtwork(model,*art.face,color);
    }
    if (head.faces[0].empty() || (!head.uv.empty() && head.uv.size()!=head.points.size()))
        throw std::invalid_argument("Invalid adjusted head geometry");
    XY minimum{inf,inf},maximum{-inf,-inf};
    for (const auto& face : head.faces[0]) for (const auto vertex : face)
        for (std::size_t a=0;a<2;++a) {
            minimum[a]=std::min(minimum[a],head.points.at(vertex)[a]);
            maximum[a]=std::max(maximum[a],head.points.at(vertex)[a]);
        }
    if (!(maximum[0]>minimum[0] && maximum[1]>minimum[1]))
        throw std::invalid_argument("The adjusted head needs a positive projection extent");
    for (const auto& face : head.faces[1]) for (const auto vertex : face)
        if (vertex>=head.points.size()) throw std::invalid_argument("Adjusted head index out of range");
    const auto [left,top,right,bottom]=art.face->box;
    const auto width=right-left,height=bottom-top;
    const auto providedUV=!head.uv.empty();
    for (auto& p : head.points) {
        const auto u=(p[0]-minimum[0])/(maximum[0]-minimum[0]);
        const auto v=(p[1]-minimum[1])/(maximum[1]-minimum[1]);
        if (!providedUV) head.uv.push_back({std::clamp(u,0.,1.),std::clamp(v,0.,1.)});
        p={left+u*width,top+v*height,(p[2]-.23)*width*.88+model.joints.at("Head")[2]*.20};
    }
    // Rotate the template in the eye frame, then register the projected
    // outline back to the painted bounds. An adjusted head has its own UVs.
    if (!adjustedHead && art.faceView.roll!=0.) {
        const auto c=std::cos(art.faceView.roll),s=std::sin(art.faceView.roll);
        XY low{inf,inf},high{-inf,-inf};
        for (auto& p : head.points) {
            const auto x=p[0]-art.faceView.center[0],y=p[1]-art.faceView.center[1];
            p[0]=c*x-s*y;
            p[1]=s*x+c*y;
        }
        for (const auto& f : head.faces[0]) for (auto i : f) for (int k=0;k<2;++k) {
            low[k]=std::min(low[k],head.points[i][k]);
            high[k]=std::max(high[k],head.points[i][k]);
        }
        for (std::size_t i=0;i<head.points.size();++i) {
            auto& p=head.points[i];
            const auto u=(p[0]-low[0])/(high[0]-low[0]),v=(p[1]-low[1])/(high[1]-low[1]);
            p[0]=left+width*u;
            p[1]=top+height*v;
            head.uv[i]={std::clamp(u,0.,1.),std::clamp(v,0.,1.)};
        }
    }
    Surface chart;
    chart.name="Standard fitted head";
    chart.zone="head";
    chart.points=std::move(head.points);
    chart.uv=std::move(head.uv);
    chart.faces=head.faces[0];
    chart.faces.insert(chart.faces.end(),head.faces[1].begin(),head.faces[1].end());
    chart.textured.resize(chart.faces.size());
    std::fill_n(chart.textured.begin(),head.faces[0].size(),1);
    chart.mask=art.face;
    const std::array artworkBox{0,0,static_cast<int>(head.artwork.width),static_cast<int>(head.artwork.height)};
    chart.frontMask=std::make_shared<Mask>(Mask{std::move(head.artwork),artworkBox,{}});
    chart.reverseRgb=color;
    const auto trunkWarp=[&](XYZ p){return trunk.warp(p);};
    const auto minNeck=std::min_element(neck.vertices.begin(),neck.vertices.end(),
        [](XYZ a,XYZ b){return a[1]<b[1];})->at(1);
    const auto contact=minNeck+.13*span(neck.vertices,1);
    const auto originalNeck=fitter.makeSurface("Neck","Neck",neck.vertices,guide);
    const auto cross=M40Slices(std::array{MeshView{neck.vertices,originalNeck.faces}}).at(contact);
    const auto fittedDatum=trunk.warp({cross[0],contact,cross[2]})[2];
    const auto gain=span(chart.points,0)/span(reference.vertices,0);
    const auto stockFront=quantile(coordinates(reference.vertices,2),.994);
    const auto oldFront=quantile(coordinates(chart.points,2),.994);
    const auto targetFront=fittedDatum+(stockFront-cross[2])*gain;
    const auto initial=span(reference.vertices,2)*gain/span(chart.points,2);
    const auto datum=oldFront-(targetFront-fittedDatum)/initial;
    const auto desired=(stockFront-quantile(coordinates(neck.vertices,2),.994))*gain;
    const auto projection=[&](double scale) {
        auto vertices=chart.points;
        for (auto& p : vertices) p[2]=fittedDatum+(p[2]-datum)*scale;
        const NeckRegistration fit(stock,{vertices,chart.faces},trunk.heightMap(),trunkWarp);
        std::vector<double> depths;
        for (const auto p : neck.vertices) depths.push_back(fit.warp(p)[2]);
        return fittedDatum+(oldFront-datum)*scale-quantile(std::move(depths),.994);
    };
    auto scale=initial;
    for (int i=0;i<3;++i) {
        const auto view=projection(scale),step=scale/100.;
        const auto slope=(projection(scale+step)-view)/step;
        if (slope<=0.) break;
        scale=std::clamp(scale+(desired-view)/slope,initial*.5,initial*2.);
    }
    const auto offset=fittedDatum-datum*scale;
    chart.details={{"zone","head"},{"standard_head",facePart},{"sagittal_scale",scale},
        {"head_depth_offset_px",offset}};
    for (auto& p : chart.points) p[2]=p[2]*scale+offset;
    const NeckRegistration fit(stock,{chart.points,chart.faces},trunk.heightMap(),trunkWarp);
    std::vector<XYZ> fitted;
    for (const auto p : neck.vertices) fitted.push_back(fit.warp(p));
    guide.zone="torso";
    guide.mask=art.neckAnatomy?art.neckAnatomy:art.neck;
    if (!art.neckAnatomy && art.neck->names==art.torso->names) {
        const auto width=double(art.torso->image.width),x=model.joints.at("Neck")[0];
        const auto top=std::max(double(art.neck->box[1]),art.face->box[3]-.099*width);
        const auto bottom=std::max(top+.075*width,art.torso->box[1]+.10*width);
        guide.mask=crop(*art.neck,{int(std::nearbyint(x-.18*width)),int(std::nearbyint(top)),
            int(std::nearbyint(x+.18*width)),int(std::nearbyint(bottom))});
    }
    auto surface=fitter.makeSurface("Neck","Neck",std::move(fitted),guide,{{"head_section_y",fit.contactY()}});
    const auto section=M40Slices(std::array{MeshView{surface.points,surface.faces}}).at(fit.contactY());
    surface.details["head_section_center"]=boost::json::array{section[0],fit.contactY(),section[2]};
    if (headAxis) {
        // Translate the whole head before deriving the scalp, ears and hair.
        // Keep the fitted neck surface independent of the head placement.
        const auto shift=(*headAxis)[2]-section[2];
        for (auto& p : chart.points) p[2]+=shift;
        chart.details["head_depth_offset_px"]=offset+shift;
    }
    return {std::move(chart),std::move(surface)};
}

Surface relief(std::string name,MaskPtr mask,const FittedEnvelope& envelope,
    int sign,bool tight,const GarmentBase* base=nullptr,double resolution=100.,std::string zone="costume",
    SupportDepth outer={},bool surfaceDetail=false,bool mirror=false,bool paintedReverse=false) {
    const Relief fit(mask,envelope,sign,tight,base,std::move(outer),mirror,surfaceDetail);
    auto volume=maskVolume(std::move(name),mask,std::move(zone),[&](auto xy,auto d){return fit.section(xy,d);},
        resolution,contourAlpha);
    if (sign<0) for (auto& value : volume.textured) value=!value;
    if (surfaceDetail || paintedReverse) volume.reverseMask=mask;
    volume.details["outward"]=sign>0?"front":"rear";
    volume.details["attachment"]=tight?"seated on fitted surface":"relief from fitted surface";
    volume.details["contour_topology"]="closed fitted silhouette";
    if (base) {
        volume.details["garment_base"]=base->group;
        volume.details["canonical_samples"]=base->examples.size();
    }
    return volume;
}

std::array<MaskPtr,2> splitLayerOrder(MaskPtr mask,std::span<const std::string> reference,const NeutralModel& model) {
    const auto& orders=model.drawOrder;
    std::vector<double> ranks;
    for (const auto& layer : reference)
        if (const auto found=orders.find(artworkKey(layer));found!=orders.end()) ranks.push_back(found->second);
    if (ranks.empty()) return {mask,{}};
    const auto middle=median(std::move(ranks));
    std::array<std::vector<MaskPtr>,2> sections;
    for (const auto& name : mask->names) {
        const auto found=orders.find(artworkKey(name));
        const auto back=found!=orders.end() && found->second>middle;
        const auto layer=std::find_if(model.layers.begin(),model.layers.end(),[&](const auto& part) {
            return part.mask->names.front()==name;
        });
        if (layer!=model.layers.end()) sections[back].push_back(layer->mask);
    }
    if (sections[1].empty()) return {mask,{}};
    if (sections[0].empty()) return {MaskPtr{},mask};
    return {mergeMasks(sections[0]),mergeMasks(sections[1])};
}

Surface fittedAppendage(std::string name,MaskPtr mask,const GarmentBase& base,std::span<const XYZ> support,
    XY pivot,const AxialSection* skirt=nullptr) {
    const auto tail=name.starts_with("Tail");
    const auto rows=linspace(mask->box[1],mask->box[3],GarmentRows);
    const auto edge=outline(*mask);
    const auto breadth=span(support,0),sagittal=span(support,2);
    const auto width=double(mask->image.width),height=double(mask->image.height);
    const auto gap=std::max(1.,std::min(width/GarmentAcross,height/GarmentRows));
    const auto length=std::hypot(width,height);
    const auto canonical=base.skirtRadius(linspace(0.,1.,GarmentRows),width);
    const auto distance=[](XY a,XY b){return std::hypot(a[0]-b[0],a[1]-b[1]);};
    XY root{};
    double best=inf;
    std::vector<double> radius,depth;
    for (std::size_t i=0;i<rows.size();++i) {
        const XY center{mask->box[0]+(edge.left[i]+edge.right[i])*width*.5,rows[i]};
        const auto d=distance(center,pivot);
        if (d<best) { best=d; root=center; }
        radius.push_back(std::max((edge.right[i]-edge.left[i])*width*.5,gap));
        depth.push_back(sagittal/(breadth/radius.back()+breadth/std::max(canonical[i],gap)));
    }
    auto near=std::vector<XYZ>(support.begin(),support.end());
    std::partial_sort(near.begin(),near.begin()+std::min(near.size(),GarmentRows),near.end(),[&](XYZ a,XYZ b) {
        return distance({a[0],a[1]},root)<distance({b[0],b[1]},root);
    });
    near.resize(std::min(near.size(),GarmentRows));
    const auto attached=quantile(coordinates(near,2),tail?0.:.5);
    auto result=maskVolume(std::move(name),mask,"added",[&](auto xy,auto distanceToEdge) {
        std::array<std::vector<double>,2> out;
        for (std::size_t i=0;i<xy.size();++i) {
            const auto p=xy[i];
            const auto r=std::max(interpolate(p[1],rows,radius),gap);
            const auto taper=std::sqrt(std::clamp(distanceToEdge[i]/r,0.,1.));
            const auto z=gap+taper*interpolate(p[1],rows,depth);
            auto center=tail?attached-distance(p,root)/length*sagittal*.5:attached;
            if (tail && skirt) {
                const auto low=skirt->centers.front()[1],high=skirt->centers.back()[1];
                const auto separation=std::max({low-p[1],p[1]-high,0.});
                const auto contact=std::clamp(1.-separation/r,0.,1.);
                center-=contact*std::max(0.,center+z-ellipseDepth(*skirt,p,false)+gap);
            }
            out[0].push_back(center+z);
            out[1].push_back(center-z);
        }
        return out;
    },tail?88.:66.);
    result.details["garment_base"]=base.group;
    result.details["canonical_samples"]=base.examples.size();
    result.details["attachment"]=boost::json::array{tail?"Pelvis":"Head"};
    result.details["contour_topology"]="closed fitted silhouette";
    return result;
}

Surface attachedVolume(std::string name,MaskPtr mask,std::string zone,const std::function<double(XY)>& attach,
    double thickness,double resolution=62.) {
    return maskVolume(std::move(name),mask,std::move(zone),[&](auto xy,auto distance) {
        std::array<std::vector<double>,2> out;
        for (std::size_t i=0;i<distance.size();++i) {
            const auto edge=std::clamp(distance[i]/std::max(1.,thickness*1.38),0.,1.);
            const auto z=thickness*(.15+.85*std::sqrt(edge));
            const auto attached=attach(xy[i]);
            out[0].push_back(attached+.70*z);
            out[1].push_back(attached-.63*z);
        }
        return out;
    },resolution);
}

Surface humanEar(std::string name,MaskPtr mask,std::span<const XYZ> support,double headDatum) {
    const XY root{double(name.back()=='L'?mask->box[0]:mask->box[2]),(mask->box[1]+mask->box[3])*.5};
    auto near=std::vector<XYZ>(support.begin(),support.end());
    const auto count=std::min<std::size_t>(20,near.size());
    std::partial_sort(near.begin(),near.begin()+count,near.end(),[&](XYZ a,XYZ b) {
        return std::hypot(a[0]-root[0],a[1]-root[1])<std::hypot(b[0]-root[0],b[1]-root[1]);
    });
    near.resize(count);
    const auto attached=std::min(quantile(coordinates(near,2),.35),headDatum);
    return attachedVolume(std::move(name),mask,"added",[=](XY){return attached;},
        .16*std::min(mask->image.width,mask->image.height));
}

Surface sleeve(MaskPtr mask,const ArmFit& arm,const Template& stock,std::string suffix,const GarmentBase& base) {
    const FittedEnvelope body(std::array{MeshView{arm.parts[0].points,arm.parts[0].faces},
        MeshView{arm.parts[1].points,arm.parts[1].faces}},{});
    const auto& upper=stock.parts.at("Upper Arm"+suffix).vertices;
    const auto ratio=span(upper,2)/span(upper,0);
    const auto [lo,hi]=base.adaptedEdges(*mask,suffix==".R");
    const auto rows=linspace(mask->box[1],mask->box[3],GarmentRows);
    auto joint=arm.joints;
    std::sort(joint.begin(),joint.end(),[](XYZ a,XYZ b){return a[1]<b[1];});
    const std::array y{joint[0][1],joint[1][1],joint[2][1]},z{joint[0][2],joint[1][2],joint[2][2]};
    const auto gap=std::max(1.,std::min(double(mask->image.width)/GarmentAcross,double(mask->image.height)/GarmentRows));
    auto volume=maskVolume("Sleeve"+suffix,mask,"costume",[&](auto xy,auto distance) {
        std::array<std::vector<double>,2> output;
        for (std::size_t i=0;i<xy.size();++i) {
            const auto p=xy[i];
            const auto left=mask->box[0]+mask->image.width*interpolate(p[1],rows,lo);
            const auto right=mask->box[0]+mask->image.width*interpolate(p[1],rows,hi);
            const auto radius=std::max(1.,(right-left)*.5);
            const auto u=std::clamp((p[0]-(left+right)*.5)/radius,-1.,1.);
            const auto center=interpolate(p[1],y,z);
            const auto rim=std::sqrt(std::clamp(distance[i]/radius,0.,1.));
            const auto depth=std::min(std::sqrt(1.-u*u),rim)*radius*ratio+gap;
            output[0].push_back(std::max(center+depth,body.bodyDepth(p,1)+gap));
            output[1].push_back(std::min(center-depth,-body.bodyDepth(p,-1)-gap));
        }
        return output;
    },124.);
    volume.details["garment_base"]=base.group;
    volume.details["canonical_samples"]=base.examples.size();
    volume.details["attachment"]=boost::json::array{"UpperArm"+suffix,"Forearm"+suffix,"Hand"+suffix};
    volume.details["garment_role"]="sleeve";
    volume.details["model_side"]=suffix.substr(1);
    volume.details["contour_topology"]="closed fitted silhouette";
    return volume;
}

std::pair<Surface,XYZ> shoeGuide(MaskPtr mask,XYZ ankle,std::string suffix) {
    const auto [left,top,right,bottom]=mask->box;
    const auto w=right-left,h=bottom-top;
    ankle[1]=std::clamp(ankle[1],top+.06*h,bottom-.27*h);
    ankle[0]=mix(ankle[0],alphaCenter(*mask)[0],.68);
    const auto rows=linspace(top+.012*h,bottom-.009*h,32);
    std::vector<double> x(rows.size(),ankle[0]),r,z;
    constexpr std::array radius{XY{0.,1.},XY{.60,.85},XY{.86,1.},XY{1.,.68}};
    for (const auto t : linspace(0.,1.,rows.size())) {
        r.push_back(.41*w*profile(t,radius));
        z.push_back(ankle[2]+.17*w*t);
    }
    static const auto spec=sectionTemplate(footTemplateChunks);
    std::array<std::vector<XY>,2> profiles{{{{0.,.56},{.62,.64},{.82,1.02},{.95,1.36},{1.,1.05}},
        depthProfile(spec)}};
    for (auto& p : profiles[1]) p[1]=.53+.32*p[1];
    auto fitted=fitAxial("Foot"+suffix,mask,rows,x,r,z,profiles,"anatomy");
    return {std::move(fitted.loft),ankle};
}

void clothClearance(const Mask& mask,const Sections& section,std::span<const XYZ> body,double torsoWidth,
    std::vector<double>& width,std::vector<double>& front,std::vector<double>& back) {
    double spacing=0.;
    for (std::size_t i=1;i<section.centers.size();++i)
        spacing=std::max(spacing,std::abs(section.centers[i][1]-section.centers[i-1][1]));
    const auto gap=.012*torsoWidth;
    for (std::size_t i=0;i<section.centers.size();++i) {
        const auto [x,y]=section.centers[i];
        const auto normal=section.normals[i];
        const auto lateral=[&](XYZ p){return std::abs((p[0]-x)*normal[0]+(p[1]-y)*normal[1]);};
        std::vector<XYZ> local;
        for (const auto p : body) if (std::abs(p[1]-y)<=spacing*1.6 && mask.contains({p[0],p[1]})) {
            local.push_back(p);
            width[i]=std::max(width[i],(lateral(p)+gap)/.88);
        }
        for (const auto p : local) {
            const auto u=lateral(p)/width[i];
            const auto weight=std::sqrt(1.-u*u);
            const auto z=p[2]-section.depth[i];
            front[i]=std::max(front[i],(z+gap)/weight*1.065);
            back[i]=std::max(back[i],(-z+gap)/weight*1.065);
        }
    }
    constexpr std::array gentle{.06,.14,.20,.20,.20,.14,.06};
    for (auto* values : {&width,&front,&back}) {
        const auto original=*values;
        for (int i=0;i<static_cast<int>(values->size());++i) {
            double sum=0.;
            for (int k=-3;k<=3;++k) sum+=gentle[k+3]*original[std::clamp(i+k,0,int(values->size())-1)];
            (*values)[i]=std::max((*values)[i],sum);
        }
    }
}

Surface bootShaft(const Template& stock,const GarmentBase& base,const FootRegistration& foot,const Surface& guide,
    const Surface& lowerLeg,const Surface& fittedFoot,std::string suffix,double torsoWidth) {
    const auto& shin=stock.parts.at("Lower Leg"+suffix).vertices;
    const auto ankle=stock.parts.at("Foot"+suffix).pivot;
    std::vector<double> distances;
    for (const auto p : shin) distances.push_back(std::abs(p[1]-ankle[1]));
    const auto quartile=quantile(distances,.25);
    std::vector<XYZ> band;
    for (std::size_t i=0;i<shin.size();++i) if (distances[i]<=quartile) band.push_back(shin[i]);
    const auto halfWidth=span(band,0)*.5;
    const auto stockDepth=coordinates(band,2);
    const auto center=median(stockDepth),rear=quantile(stockDepth,.04),anterior=quantile(stockDepth,.96);
    const M40Slices leg(std::array{MeshView{lowerLeg.points,lowerLeg.faces}});
    const auto contact=foot.warp(ankle)[1];
    const auto extent=std::max(1.,leg.rows().back()-contact);
    const auto& mask=guide.mask;
    const auto gauge=std::max(1.,std::min(double(mask->image.width)/GarmentAcross,double(mask->image.height)/GarmentRows));
    const auto stations=linspace(0.,std::min(.86,foot.start+.20),23);
    const auto learned=base.skirtRadius(stations,mask->image.width);
    std::vector<double> front,back;
    Sections section;
    for (std::size_t i=0;i<stations.size();++i) {
        const auto slice=guide.sections->at(stations[i]);
        const auto y=slice.center[1];
        const auto r=std::max(slice.radius,learned[i]);
        const auto [l,h]=leg.depthBounds(y);
        const auto mid=(l+h)*.5;
        const auto seat=1.-ease((y-contact)/extent);
        section.centers.push_back(slice.center);
        section.normals.push_back(slice.normal);
        section.radius.push_back(r);
        section.depth.push_back(mix(slice.depth,mid,seat));
        front.push_back(mix(r*(anterior-center)/halfWidth,h-mid+gauge,seat));
        back.push_back(mix(r*(center-rear)/halfWidth,mid-l+gauge,seat));
    }
    auto geometry=lowerLeg.points;
    geometry.insert(geometry.end(),fittedFoot.points.begin(),fittedFoot.points.end());
    clothClearance(*mask,section,geometry,torsoWidth,section.radius,front,back);
    return makeLoft("Boot shaft"+suffix,mask,"costume",std::move(section),front,back,
        {{"garment_base",base.group},{"canonical_samples",base.examples.size()},
         {"ankle_reference","fitted lower-leg anterior and posterior depth per section"},
         {"attachment","cloth envelope with clearance around the fitted M40 body"}});
}

const boost::json::object& handTemplate() {
    static const auto geometry=sectionTemplate(handTemplateChunks);
    return geometry;
}

void fitHand(const Template& stock,M40TemplateFit& fitter,const ArmFit& arm,const Joints& joints,std::string suffix,
    MaskPtr hand,const std::array<MaskPtr,5>& fingers,MaskPtr skin,RGB color,Surfaces& parts) {
    const auto palm="Palm"+suffix;
    const auto wrist=stock.parts.at(palm).pivot,elbow=stock.parts.at("Lower Arm"+suffix).pivot;
    const auto p=arm.joints[2],q=arm.joints[1];
    const auto sourceLength=std::hypot(wrist[0]-elbow[0],wrist[1]-elbow[1]);
    const auto targetLength=std::hypot(p[0]-q[0],p[1]-q[1]);
    const XY x{(wrist[0]-elbow[0])/sourceLength,(wrist[1]-elbow[1])/sourceLength};
    const XY y{(p[0]-q[0])/targetLength,(p[1]-q[1])/targetLength};
    const std::array names{palm,"Thumb"+suffix,"Index Finger"+suffix,"Middle Finger"+suffix,
        "Ring Finger"+suffix,"Little Finger"+suffix};
    std::array<XY,2> source{{{inf,inf},{-inf,-inf}}},target=source;
    const auto local=[](XYZ a,XYZ b,XY d) {
        const auto x=a[0]-b[0],y=a[1]-b[1];
        return XY{x*d[0]+y*d[1],x*d[1]-y*d[0]};
    };
    double seat=-inf,palmEdge=inf;
    for (const auto v : stock.parts.at("Lower Arm"+suffix).vertices)
        seat=std::max(seat,local(v,wrist,x)[0]);
    for (const auto v : stock.parts.at(palm).vertices) palmEdge=std::min(palmEdge,local(v,wrist,x)[0]);
    const auto seatPalm=[&](Surface& surface) {
        const auto& original=stock.parts.at(palm).vertices;
        for (std::size_t i=0;i<original.size();++i)
            surface.points[i]=skinBetween(arm.forearmWarp(original[i]),surface.points[i],
                local(original[i],wrist,x)[0],0.,seat-palmEdge);
    };
    if (hand && std::all_of(fingers.begin(),fingers.end(),[](const auto& mask){return bool(mask);})) {
        const auto center=alphaCenter(*hand);
        const auto handWidth=double(hand->image.width),handHeight=double(hand->image.height);
        const auto handSize=std::min(handWidth,handHeight);
        const auto length=std::hypot(center[0]-p[0],center[1]-p[1]);
        const XY axis=length<=.01?y:XY{(center[0]-p[0])/length,(center[1]-p[1])/length};
        const auto palmLength=std::hypot(handWidth*axis[0],handHeight*axis[1]);
        const std::array joint{XYZ{center[0]-.44*palmLength*axis[0],center[1]-.44*palmLength*axis[1],p[2]},
            XYZ{center[0]+.43*palmLength*axis[0],center[1]+.43*palmLength*axis[1],p[2]}};
        const auto palmMesh=fitLimb(palm,hand,joint,handTemplate(),handSize*.40,"anatomy",24,true);
        auto solid=fitter.fit(palm,palmMesh);
        seatPalm(solid);
        parts.emplace(palm,std::move(solid));
        for (std::size_t i=0;i<fingers.size();++i) {
            const auto& mask=fingers[i];
            const auto fc=alphaCenter(*mask);
            const auto directionLength=std::max(1.e-12,std::hypot(fc[0]-center[0],fc[1]-center[1]));
            const XY direction{(fc[0]-center[0])/directionLength,(fc[1]-center[1])/directionLength};
            const auto ring=std::span(palmMesh.points).subspan((i==0?12:18)*40,40);
            XYZ mid{};
            for (const auto v : ring) for (std::size_t k=0;k<3;++k) mid[k]+=v[k]/40.;
            const XY lateral{ring[0][0]-mid[0],ring[0][1]-mid[1]};
            const auto amount=std::clamp(((fc[0]-mid[0])*lateral[0]+(fc[1]-mid[1])*lateral[1])/
                (lateral[0]*lateral[0]+lateral[1]*lateral[1]),-.56,.56);
            const XY start{mid[0]+amount*lateral[0],mid[1]+amount*lateral[1]};
            std::vector<XY> pixels;
            std::vector<double> projected;
            for (const auto row : linspace(mask->box[1],mask->box[3],40))
                for (const auto column : linspace(mask->box[0],mask->box[2],40))
                    if (mask->contains({column,row})) {
                        pixels.push_back({column,row});
                        projected.push_back((column-start[0])*direction[0]+(row-start[1])*direction[1]);
                    }
            if (projected.empty()) throw std::invalid_argument("No visible digit artwork for "+names[i+1]);
            const auto t=std::max(quantile(projected,.96),.35*std::max(mask->image.width,mask->image.height));
            const auto threshold=quantile(projected,.88);
            XY distal{};
            std::size_t count=0;
            for (std::size_t index=0;index<pixels.size();++index) if (projected[index]>=threshold) {
                for (std::size_t k=0;k<2;++k) distal[k]+=pixels[index][k];
                ++count;
            }
            const XY tip{mix(distal[0]/count,start[0]+t*direction[0],.15),
                mix(distal[1]/count,start[1]+t*direction[1],.15)};
            const auto z=p[2]+mix(.06,-.06,i/4.)*handSize;
            const std::array joints{XYZ{start[0],start[1],mid[2]},XYZ{fc[0],fc[1],z},XYZ{tip[0],tip[1],z}};
            const auto radius=std::max(2.,.27*std::min(mask->image.width,mask->image.height));
            const auto& name=names[i+1];
            auto guide=fitLimb(name,mask,joints,handTemplate(),radius,"anatomy",18,true,true);
            guide.details["attachment"]="root inside fitted palm section";
            parts.emplace(name,fitter.fit(name,guide));
        }
        return;
    }
    if (hand && std::any_of(fingers.begin(),fingers.end(),[](const auto& mask){return bool(mask);})) {
        std::vector<MaskPtr> combined{hand};
        combined.insert(combined.end(),fingers.begin(),fingers.end());
        hand=mergeMasks(combined);
    }
    XY mean{};
    std::size_t vertices=0;
    for (const auto& name : names) for (const auto v : stock.parts.at(name).vertices) {
        mean[0]+=v[0]; mean[1]+=v[1]; ++vertices;
    }
    const auto unit=[](XY direction) {
        const auto magnitude=std::max(std::hypot(direction[0],direction[1]),1.e-12);
        return XY{direction[0]/magnitude,direction[1]/magnitude};
    };
    const auto sourceAxis=unit({mean[0]/vertices-wrist[0],mean[1]/vertices-wrist[1]});
    const auto targetWrist=joints.at("Hand"+suffix),targetElbow=joints.at("Forearm"+suffix);
    const auto center=hand?alphaCenter(*hand):XY{targetWrist[0],targetWrist[1]};
    auto targetAxis=unit({center[0]-targetWrist[0],center[1]-targetWrist[1]});
    if (std::hypot(targetAxis[0],targetAxis[1])<.01)
        targetAxis=unit({targetWrist[0]-targetElbow[0],targetWrist[1]-targetElbow[1]});
    for (const auto& name : names) for (const auto v : stock.parts.at(name).vertices) {
        const auto u=local(v,wrist,sourceAxis);
        for (std::size_t a=0;a<2;++a) { source[0][a]=std::min(source[0][a],u[a]); source[1][a]=std::max(source[1][a],u[a]); }
    }
    if (hand) {
        std::array<std::vector<double>,2> samples;
        for (const auto a : linspace(hand->box[0],hand->box[2],72))
            for (const auto b : linspace(hand->box[1],hand->box[3],72)) if (hand->contains({a,b})) {
                const auto u=local({a,b,0.},targetWrist,targetAxis);
                for (std::size_t k=0;k<2;++k) samples[k].push_back(u[k]);
            }
        if (!samples[0].empty()) for (std::size_t k=0;k<2;++k) {
            target[0][k]=quantile(samples[k],.01);
            target[1][k]=quantile(samples[k],.99);
        }
    }
    Surface guide;
    guide.zone="anatomy";
    guide.mask=hand?hand:skin;
    if (!hand) guide.solidRgb=color;
    for (const auto& name : names) {
        std::vector<XYZ> out;
        for (const auto v : stock.parts.at(name).vertices) {
            auto fitted=arm.forearmWarp(v);
            if (target[1][0]>target[0][0] && target[1][1]>target[0][1]) {
                auto u=local(v,wrist,sourceAxis);
                const XY scale{(target[1][0]-target[0][0])/(source[1][0]-source[0][0]),
                    (target[1][1]-target[0][1])/(source[1][1]-source[0][1])};
                for (std::size_t k=0;k<2;++k) u[k]=target[0][k]+(u[k]-source[0][k])*scale[k];
                fitted={targetWrist[0]+u[0]*targetAxis[0]+u[1]*targetAxis[1],
                    targetWrist[1]+u[0]*targetAxis[1]-u[1]*targetAxis[0],
                    targetWrist[2]+(v[2]-wrist[2])*std::sqrt(scale[0]*scale[1])};
            }
            out.push_back(fitted);
        }
        auto surface=fitter.makeSurface(name,name,std::move(out),guide,
            {{"attachment","M40 palm and five fingers share one fitted local frame"}});
        if (name==palm) seatPalm(surface);
        surface.details["model_side"]=suffix.substr(1);
        parts.emplace(name,std::move(surface));
    }
}

std::pair<Surface,AxialSection> skirtShell(MaskPtr mask,MaskPtr hem,MaskPtr belt,const GarmentBase& base,
    const Surface& hip,std::span<const XYZ> legs,double torsoWidth) {
    auto rows=linspace(mask->box[1]+double(mask->image.height)/GarmentRows,
        mask->box[3]-double(mask->image.height)/GarmentRows,35);
    if (belt) rows=linspace(alphaCenter(*belt)[1],rows.back(),rows.size());
    const auto prior=base.skirtRadius(linspace(0.,1.,rows.size()),hem->image.width);
    auto silhouette=silhouetteProfile(*hem,rows,prior);
    const auto z=coordinates(hip.points,2);
    const auto middle=median(z);
    const auto low=quantile(z,.04),high=quantile(z,.96),hipWidth=span(hip.points,0)*.5;
    const auto aspect=(high-low)/(2.*hipWidth);
    std::vector<XY> centers;
    std::vector<double> front,back,depth(rows.size(),middle);
    for (std::size_t i=0;i<rows.size();++i) {
        auto& width=silhouette.radius[i];
        auto& axis=silhouette.center[i];
        if (belt) {
            const auto blend=ease((rows[i]-rows.front())/belt->image.height);
            axis=mix(alphaCenter(*belt)[0],axis,blend);
            width=mix(belt->image.width*.5,width,blend);
        }
        centers.push_back({axis,rows[i]});
        const auto roll=std::max(0.,width-hipWidth);
        front.push_back(high-middle+roll*aspect);
        back.push_back(middle-low+roll*aspect);
    }
    clothClearance(*mask,{centers,std::vector<XY>(rows.size(),{1.,0.}),{},depth},legs,torsoWidth,
        silhouette.radius,front,back);
    auto skirt=clothShell("Skirt fitted shell",mask,*hem,centers,silhouette.radius,depth,front,back,silhouette.hemRange);
    skirt.details["garment_base"]=base.group;
    skirt.details["canonical_samples"]=base.examples.size();
    return {std::move(skirt),AxialSection{std::move(centers),std::move(silhouette.radius),std::move(depth),
        std::move(front),std::move(back)}};
}

void clearWrap(Surface& wrap,const Surface& body,double resolution) {
    const auto count=wrap.points.size()/2;
    const auto probe=std::max(wrap.mask->image.width,wrap.mask->image.height)/resolution;
    const auto view=MeshView{body.points,body.faces};
    const M40Slices sections(std::array{view});
    const AnteriorChart chart(view.points,view.faces);
    std::vector<double> thick,inner,required;
    std::vector<std::set<std::uint32_t>> neighbors(count);
    for (const auto& face : wrap.faces) {
        if (*std::max_element(face.begin(),face.end())>=count) continue;
        for (std::size_t i=0;i<3;++i) {
            const auto a=face[i],b=face[(i+1)%3];
            neighbors[a].insert(b);
            neighbors[b].insert(a);
        }
    }
    for (std::size_t i=0;i<count;++i) {
        const auto p=wrap.points[count+i];
        thick.push_back(wrap.points[i][2]-p[2]);
        const auto [center,r,mid]=sections.at(p[1]);
        const auto [back,front]=sections.depthBounds(p[1]);
        const auto radius=r+probe,u=(p[0]-center)/radius;
        const auto t=1.-u*u;
        const auto arc=t/std::sqrt(std::abs(t)+probe/radius);
        const auto z=(back+front)*.5+(front-back)*.5*std::clamp(arc,-1.,1.);
        auto guard=-inf;
        for (const auto a : {-1,0,1}) for (const auto b : {-1,0,1})
            guard=std::max(guard,chart.sample({p[0]+a*probe*.5,p[1]+b*probe*.5},-inf)+probe*.5);
        inner.push_back(z);
        required.push_back(std::max(0.,guard-z));
    }
    const auto thickness=median(std::move(thick));
    auto lift=required;
    for (int step=0;step<6;++step) {
        auto current=lift;
        for (std::size_t i=0;i<count;++i) {
            double sum=0.;
            for (const auto j : neighbors[i]) sum+=current[j];
            lift[i]=std::max(required[i],.5*(current[i]+sum/std::max<std::size_t>(1,neighbors[i].size())));
        }
    }
    for (std::size_t i=0;i<count;++i) {
        wrap.points[count+i][2]=inner[i]+lift[i];
        wrap.points[i][2]=inner[i]+lift[i]+thickness;
    }
    wrap.details["clearance"]="local clearance against the joined torso, pelvis and thighs";
    wrap.details["depth_profile"]="elliptical hip section with rearward return outside the flanks";
}

Surface fittedFrill(MaskPtr mask,const AxialSection& skirt) {
    const auto rows=linspace(mask->box[1]+.5,mask->box[3]-.5,GarmentRows/2);
    std::vector<double> parentY,anchor;
    for (const auto xy : skirt.centers) parentY.push_back(xy[1]);
    for (const auto y : rows) anchor.push_back(interpolate(y,parentY,skirt.width));
    auto outline=silhouetteProfile(*mask,rows,anchor);
    std::vector<XY> xy;
    for (std::size_t i=0;i<rows.size();++i) xy.push_back({outline.center[i],rows[i]});
    const auto gauge=std::max(1.,double(mask->image.height)/rows.size());
    std::vector<double> depth,front,back;
    for (std::size_t i=0;i<rows.size();++i) {
        const auto y=rows[i];
        const auto ease=std::max(outline.radius[i]/anchor[i],1.)+gauge/anchor[i];
        depth.push_back(interpolate(y,parentY,skirt.centerDepth));
        front.push_back(interpolate(y,parentY,skirt.front)*ease);
        back.push_back(interpolate(y,parentY,skirt.rear)*ease);
        outline.radius[i]+=gauge;
    }
    auto result=clothShell("Skirt frill",mask,*mask,xy,outline.radius,depth,front,back,outline.hemRange);
    result.details["attachment"]="scalloped frill sharing the parent skirt's elliptical depth datum";
    return result;
}

void surfaceNormals(Surface& part,Frame frame) {
    auto projected=part.points;
    for (auto& p : projected) p=projectPoint(p,frame);
    part.normals=normals(projected,part.faces);
}

void textureSkin(Surface& part) {
    for (std::size_t i=0;i<part.faces.size();++i) {
        const auto [a,b,c]=part.faces[i];
        const auto u=(part.points[a][0]+part.points[b][0]+part.points[c][0])/3.;
        const auto v=(part.points[a][1]+part.points[b][1]+part.points[c][1])/3.;
        part.textured[i]=part.normals[a][2]+part.normals[b][2]+part.normals[c][2]>0. &&
            part.mask && part.mask->contains({u,v});
    }
    part.details["preserved_skin_topology"]=true;
}

void blendJoint(Surface& a,Surface& b,double radius,const std::function<bool(XYZ)>& region) {
    std::array parts{&a,&b};
    const std::array before{a.normals,b.normals};
    std::array<std::vector<std::size_t>,2> candidates;
    for (std::size_t side=0;side<2;++side)
        for (std::size_t i=0;i<parts[side]->points.size();++i)
            if (region(parts[side]->points[i])) candidates[side].push_back(i);
    for (std::size_t side=0;side<2;++side) {
        const auto& other=*parts[1-side];
        auto& part=*parts[side];
        std::size_t count=0;
        for (const auto i : candidates[side]) {
            const auto p=part.points[i],n=before[side][i];
            auto distance=radius;
            auto neighbor=n;
            for (const auto j : candidates[1-side]) {
                const auto q=other.points[j],m=before[1-side][j];
                if (n[0]*m[0]+n[1]*m[1]+n[2]*m[2]<=0.) continue;
                const auto d=std::hypot(p[0]-q[0],p[1]-q[1],p[2]-q[2]);
                if (d<distance) { distance=d; neighbor=m; }
            }
            if (distance>=radius) continue;
            const auto w=.5*ease(1.-distance/radius);
            const XYZ result{mix(n[0],neighbor[0],w),mix(n[1],neighbor[1],w),mix(n[2],neighbor[2],w)};
            const auto length=std::hypot(result[0],result[1],result[2]);
            part.normals[i]={result[0]/length,result[1]/length,result[2]/length};
            ++count;
        }
        if (count) {
            auto& details=part.details["joint_normal_blend_vertices"];
            if (details.is_null()) details=boost::json::object{};
            details.as_object()[other.name]=count;
        }
    }
}

void blendNormals(Surfaces& parts,const Template& stock,const TrunkRegistration& trunk) {
    const auto contact=[&](const std::string& a,const std::string& b) {
        auto& first=parts.at(a);
        auto& second=parts.at(b);
        const auto f=coordinates(first.points,1),s=coordinates(second.points,1);
        const auto [lo,hi]=std::minmax_element(f.begin(),f.end());
        const auto [begin,end]=std::minmax_element(s.begin(),s.end());
        const auto low=std::max(*lo,*begin),high=std::min(*hi,*end),radius=(high-low)*.5;
        if (radius>0.) blendJoint(first,second,radius,
            [=](XYZ p){return low-radius<=p[1] && p[1]<=high+radius;});
    };
    contact("Torso","Neck");
    for (const std::string side : {".L",".R"}) {
        const auto label="Upper Arm"+side;
        const auto& source=stock.parts.at(label);
        const auto p=source.pivot;
        const auto& data=parts.at(label).details.at("shoulder_socket_px").as_array();
        const XYZ anchor{data[0].as_double(),data[1].as_double(),data[2].as_double()};
        double width=0.;
        for (const auto q : source.vertices) if (q[1]<=p[1])
            width=std::max(width,std::hypot(q[0]-p[0],q[1]-p[1],q[2]-p[2]));
        const auto radius=width*trunk.scale();
        blendJoint(parts.at("Torso"),parts.at(label),radius,[=](XYZ q) {
            return std::hypot(q[0]-anchor[0],q[1]-anchor[1],q[2]-anchor[2])<=2.*radius;
        });
        contact("Lower Hip","Upper Leg"+side);
        contact(label,"Lower Arm"+side);
        contact("Lower Arm"+side,"Palm"+side);
        contact("Upper Leg"+side,"Lower Leg"+side);
        contact("Lower Leg"+side,"Foot"+side);
    }
}

void placeInRestView(Surface& surface,const RestView& view) {
    surface.details["rest_yaw_rad"]=view.yaw;
    surface.details["rest_roll_rad"]=view.roll;
    if (view.yaw==0.) return;
    for (auto& p : surface.points) p[2]=view.depth(p);
    // Supplied seam normals are already in the right/up/forward frame.
    for (auto& n : surface.normals) {
        const auto k=std::sin(view.yaw)*n[2];
        n[0]+=k*std::cos(view.roll);
        n[1]-=k*std::sin(view.roll);
        n[2]*=std::cos(view.yaw);
        const auto norm=std::max(1.e-20,std::hypot(n[0],n[1],n[2]));
        for (auto& v : n) v/=norm;
    }
    for (auto key : {"chest_relief_peak_px","chest_nipple_estimate_px","head_section_center"}) {
        if (auto* point=surface.details.if_contains(key)) {
            auto& a=point->as_array();
            a[2]=view.depth({a[0].to_number<double>(),a[1].to_number<double>(),a[2].to_number<double>()});
        }
    }
}

FittedBody fitNeutral(const Template& stock,const NeutralModel& model,const Garments& garments,
    const FaceMesh* adjustedHead,RestViews* views=nullptr) {
    core::processing::ngCheckpoint();
    const auto art=resolveRoles(stock,model);
    const auto& j=model.joints;
    const TrunkRegistration trunk(stock,j,art.trunk);
    M40TemplateFit fitter(stock);
    const auto color=dominantColor(art.face->image);
    FittedBody result{model.frame,{}};
    RestView bodyView;
    const auto emit=[&](Surface surface) {
        core::processing::ngCheckpoint();
        placeInRestView(surface,surface.zone=="head"?art.faceView:bodyView);
        result.meshes.push_back(fittedMesh(std::move(surface),model.frame));
    };
    Surfaces parts;
    std::vector<Surface> supports,panels;
    Surface guide;
    guide.mask=art.face;
    guide.zone="torso";
    const auto make=[&](const std::string& name,Surface chart,const auto& warp,const boost::json::object& details) {
        std::vector<XYZ> points;
        for (const auto p : stock.parts.at(name).vertices) points.push_back(warp(p));
        auto surface=fitter.makeSurface(name,name,std::move(points),chart,details);
        parts.emplace(name,std::move(surface));
    };
    const auto warp=[&](XYZ point){return trunk.warp(point);};
    guide.mask=art.trunk.torso?art.trunk.torso:art.face;
    if (!art.trunk.torso) guide.solidRgb=color;
    auto torsoDetails=trunk.details();
    torsoDetails["projection_frame"]=boost::json::array{model.frame.centerX,model.frame.floor,model.frame.scale};
    make("Torso",guide,warp,torsoDetails);
    guide.mask=art.pelvis?art.pelvis:art.face;
    guide.solidRgb=art.pelvis?std::nullopt:std::optional{color};
    make("Lower Hip",guide,warp,{{"pelvic_registration",trunk.pelvisDetails()}});
    result.bodyJoints["Pelvis"]=warp(stock.parts.at("Lower Hip").pivot);
    const auto& torsoMesh=parts.at("Torso");
    const M40Slices torsoSections(std::array{MeshView{torsoMesh.points,torsoMesh.faces}});
    const auto center=[&](XYZ joint) {
        const auto at=torsoSections.at(joint[1]);
        return XYZ{joint[0],joint[1],at[2]};
    };
    // The lower cervical pivot belongs to the trunk. The head contact used
    // below is at the opposite end of the neck and has its own depth frame.
    using Slot=ext::nodes::StandardDepthSlot;
    double cervicalDepth=inf;
    XYZ* neckBase=nullptr;
    for (const auto& spec : ext::nodes::standardDepthSlots) {
        const bool collar=spec.slot==Slot::ClavicleL || spec.slot==Slot::ClavicleR;
        if (!collar && spec.slot!=Slot::Spine && spec.slot!=Slot::Chest && spec.slot!=Slot::Neck) continue;
        const auto origin=j.find(spec.templateKey);
        if (origin==j.end()) continue;
        auto& pivot=result.bodyJoints[std::string(spec.templateKey)];
        pivot=center(origin->second);
        if (collar) {
            // Place the cervical axis halfway from the clavicle roots to the
            // posterior surface at their own height, independent of model scale.
            const auto back=torsoSections.depthBounds(pivot[1])[0];
            cervicalDepth=std::min(cervicalDepth,mix(pivot[2],back,.5));
        }
        if (spec.slot==Slot::Neck) neckBase=&pivot;
    }
    if (neckBase) (*neckBase)[2]=std::min((*neckBase)[2],cervicalDepth);
    auto chestGuide=guide;
    chestGuide.zone="chest";
    chestGuide.mask=art.chest;
    chestGuide.solidRgb.reset();
    auto bust=fitChest(stock,fitter,trunk,parts.at("Torso"),chestGuide,art,j,bodyView);
    for (std::size_t i=0;i<bust.size();++i) {
        bust[i].details["model_side"]=i ? "R" : "L";
        parts.emplace(bust[i].name,std::move(bust[i]));
    }
    auto [head,neck]=fitHead(stock,fitter,model,trunk,art,adjustedHead,color,neckBase);
    parts.emplace("Neck",std::move(neck));
    std::vector<Triangle> posterior;
    for (std::size_t i=0;i<head.faces.size();++i) if (!head.textured[i]) posterior.push_back(head.faces[i]);
    if (!posterior.empty())
        emit(scalpShell(head.points,posterior,art.scalp?art.scalp:art.face,
            art.face->image.width,art.face->image.height,art.face->box[3]));
    for (std::size_t s=0;s<2;++s) {
        core::processing::ngCheckpoint();
        const char side=s?'R':'L';
        const auto suffix=std::string(".")+side;
        const auto legJoints=[&](const LegRegistration& registration,const FootRegistration* shoe) {
            result.bodyJoints["Thigh"+suffix]=fittedLeg(trunk,registration,stock.parts.at("Upper Leg"+suffix).pivot);
            result.bodyJoints["Shin"+suffix]=fittedLeg(trunk,registration,stock.parts.at("Lower Leg"+suffix).pivot);
            const auto foot=stock.parts.at("Foot"+suffix).pivot;
            result.bodyJoints["Foot"+suffix]=shoe ? shoe->warp(foot) : fittedLeg(trunk,registration,foot);
        };
        const auto foot=art.feet[s];
        auto ankle=j.at("Foot"+suffix);
        const auto& hipPivot=stock.parts.at("Upper Leg"+suffix).pivot;
        const auto& anklePivot=stock.parts.at("Foot"+suffix).pivot;
        ankle[2]=trunk.warp(hipPivot)[2]+(anklePivot[2]-hipPivot[2])*trunk.scale();
        if (foot) {
            auto [shoe,anchor]=shoeGuide(foot,ankle,suffix);
            const auto begin=art.bareFoot[s]?0.:std::max(0.,1.-1.16*double(foot->image.width)/foot->image.height);
            auto registration=registerFoot(stock,side,shoe,begin,trunk.scale());
            auto leg=registerLeg(stock,trunk,j,side,art.face,art.trunk.legs[s].mask,art.trunk.skirt,foot,
                anchor,&registration,art.hipCover.get());
            boost::json::object restBones;
            for (const std::string stem : {"Thigh","Shin"}) {
                const auto key=stem+suffix;
                if (const auto rest=model.bones.find(key);rest!=model.bones.end()) {
                    const auto tuple=[](XYZ p){return boost::json::array{p[0],p[1],p[2]};};
                    restBones[key]=boost::json::array{tuple(rest->second.restHead),tuple(rest->second.restTail)};
                }
            }
            leg.guide.details["depth_bones_rest_px"]=std::move(restBones);
            if (const auto& mask=art.legArt[s]; mask) {
                leg.guide.mask=mask;
                const auto palette=dominantColor(mask->image);
                if (*std::max_element(palette.begin(),palette.end())<*std::max_element(color.begin(),color.end())*.25) {
                    std::vector<MaskPtr> covers{art.skirt};
                    covers.insert(covers.end(),art.frills.begin(),art.frills.end());
                    for (const auto& [name,panel] : art.panels)
                        if (name.starts_with("Side skirt panel and train.")) covers.push_back(panel);
                    leg.guide.mask=compositeColor(model,mask,covers);
                }
            } else leg.guide.solidRgb=color;
            for (const auto prefix : {"Upper Leg","Lower Leg"})
                make(prefix+suffix,leg.guide,[&](XYZ p){return fittedLeg(trunk,leg.registration,p);},leg.guide.details);
            registration.leg=&leg.registration;
            legJoints(leg.registration,&registration);
            make("Foot"+suffix,shoe,[&](XYZ p){return registration.warp(p);},
                {{"attachment","proximal shoe depth registered to both sides of the lower-leg section"}});
            if (begin>.20) supports.push_back(bootShaft(stock,garments.at("cuff"),registration,shoe,
                parts.at("Lower Leg"+suffix),parts.at("Foot"+suffix),suffix,art.torso->image.width));
        } else {
            auto leg=registerLeg(stock,trunk,j,side,art.face,art.trunk.legs[s].mask,art.trunk.skirt,{},
                ankle,nullptr,art.hipCover.get());
            legJoints(leg.registration,nullptr);
            for (const auto prefix : {"Upper Leg","Lower Leg","Foot"})
                make(prefix+suffix,leg.guide,[&](XYZ p){return fittedLeg(trunk,leg.registration,p);},leg.guide.details);
        }
        core::processing::ngCheckpoint();
        for (const auto prefix : {"Upper Leg","Lower Leg","Foot"})
            parts.at(prefix+suffix).details["model_side"]=std::string(1,side);
        auto arm=fitArm(stock,fitter,trunk,j,side,art.arms[s],art.sleeves[s],art.hands[s],art.face,
            std::array{&parts.at("Torso"),&parts.at("Lower Hip")},art.handAnchors[s]);
        result.bodyJoints["Arm.Hang"+suffix]=arm.joints[0];
        result.bodyJoints["UpperArm"+suffix]=arm.joints[0];
        result.bodyJoints["Forearm"+suffix]=arm.joints[1];
        result.bodyJoints["Hand"+suffix]=arm.joints[2];
        if (art.sleeves[s]) {
            const auto cloth=art.compositeSleeve[s]?compositeColor(model,art.sleeves[s]):art.sleeves[s];
            supports.push_back(sleeve(cloth,arm,stock,suffix,garments.at("sleeve")));
        }
        fitHand(stock,fitter,arm,j,suffix,art.hands[s],art.fingers[s],art.face,color,parts);
        for (auto& part : arm.parts) {
            part.details["model_side"]=std::string(1,side);
            if (art.armArt[s]) { part.mask=art.armArt[s]; part.solidRgb.reset(); }
            parts.emplace(part.name,std::move(part));
        }
    }
    for (auto& [name,part] : parts) surfaceNormals(part,model.frame);
    trunk.setJoinedNormals(parts.at("Torso"));
    trunk.setJoinedNormals(parts.at("Lower Hip"));
    blendNormals(parts,stock,trunk);
    bool revised=false;
    if (art.trunk.torso && art.trunk.torso->names==art.neck->names && art.arms[0] && art.arms[1]) {
        const auto neckY=j.at("Neck")[1];
        const auto shoulder=(j.at("UpperArm.L")[1]+j.at("UpperArm.R")[1])*.5;
        const auto transition=std::max(1.,(shoulder-neckY)*.5);
        const auto armEnd=std::min(j.at("Forearm.L")[1],j.at("Forearm.R")[1]);
        const auto joinEnd=std::min(j.at("Chest")[1],armEnd-transition);
        const auto start=neckY-transition,end=std::min(armEnd,joinEnd+2.*transition);
        // The shoulder outline only observes torso and arm layers. Independent
        // anatomical bases already have their own silhouettes and landmarks.
        std::vector<Surface*> targets{&parts.at("Neck"),&parts.at("Torso")};
        if (parts.at("Breasts.L").details.at("chest_fit").as_string()=="template")
            targets.insert(targets.end(),{&parts.at("Breasts.L"),&parts.at("Breasts.R")});
        targets.insert(targets.end(),{&parts.at("Upper Arm.L"),&parts.at("Upper Arm.R")});
        auto shoulderSurface=joinedSurface(targets);
        fitArtworkOutline(shoulderSurface,std::array{art.trunk.torso.get(),art.arms[0].get(),art.arms[1].get()},
            start,end,[=](double y){return ease((y-start)/transition)*ease((end-y)/(end-joinEnd));});
        distributePoints(shoulderSurface,targets);
        revised=true;
    }
    const std::array hipParts{&parts.at("Torso"),&parts.at("Lower Hip"),&parts.at("Upper Leg.L"),&parts.at("Upper Leg.R")};
    auto hips=joinedSurface(hipParts);
    fitPelvisOutline(hips,trunk);
    if (art.pelvis && trunk.hasPaintedCrotch() && art.trunk.legs[0].mask && art.trunk.legs[1].mask) {
        const auto& pelvis=trunk.pelvisDetails();
        const auto waist=pelvis.at("waist_y_px").to_number<double>();
        const auto seam=pelvis.at("hip_top_y_px").to_number<double>();
        const auto crotch=pelvis.at("crotch_y_px").to_number<double>();
        const std::array mask{art.pelvis.get(),art.trunk.legs[0].mask.get(),art.trunk.legs[1].mask.get()};
        if (std::all_of(mask.begin()+1,mask.end(),[&](const auto* m){return waist<m->box[1] && m->box[1]<crotch;})) {
            const auto transition=seam-waist;
            fitArtworkOutline(hips,mask,waist,crotch,[&](double y) {
                return ease((y-waist)/transition)*ease((crotch-y)/transition);
            });
            revised=true;
        }
    }
    distributePoints(hips,hipParts);
    if (revised) for (auto& [name,part] : parts) surfaceNormals(part,model.frame);
    const auto torsoViews=meshViews(parts,{"Torso","Lower Hip","Breasts.L","Breasts.R"});
    const auto dressViews=meshViews(parts,{"Torso","Lower Hip","Breasts.L","Breasts.R",
        "Upper Leg.L","Upper Leg.R","Lower Leg.L","Lower Leg.R"});
    const FittedEnvelope torso(torsoViews,art.torso->names),dress(dressViews,art.torso->names),
        skull(std::array{MeshView{head.points,head.faces}},art.face->names);
    const auto& drape=garments.at("drape");
    auto topwear=art.topwear,apron=art.apron;
    if (topwear && art.skirt && !art.integratedApron.empty()) {
        const auto waist=trunk.pelvisDetails().at("waist_y_px").to_number<double>();
        if (std::any_of(art.integratedApron.begin(),art.integratedApron.end(),[&](const auto& part) {
            return part->box[1]<waist && waist<part->box[3];
        })) {
            const auto [x,y,r,b]=topwear->box;
            apron=trimMask(*topwear,{x,int(std::nearbyint(waist)),r,b});
            topwear=trimMask(*topwear,{x,y,r,int(std::nearbyint(waist+1.))});
        }
    }
    const auto& bodice=garments.at("bodice");
    const std::array<std::string,3> anchors{"Neck","Chest","Spine"};
    const auto stockSection=torsoChart(art.torso,j);
    const auto& trunkSurface=parts.at("Torso");
    const AnteriorChart frontTrunk(trunkSurface.points,trunkSurface.faces);
    std::vector<AnteriorChart> frontChest;
    for (const auto* name : {"Breasts.L","Breasts.R","Lower Hip"}) {
        const auto& part=parts.at(name);
        frontChest.emplace_back(part.points,part.faces);
    }
    const auto closePanel=[&](std::string name,MaskPtr mask) {
        const auto gap=std::max(1.,std::min(double(mask->image.width)/GarmentAcross,
            double(mask->image.height)/GarmentRows));
        const auto trim=name=="Bodice trim and collar";
        auto panel=bodice.panel(std::move(name),mask,[&](auto xy,auto distance) {
            std::array<std::vector<double>,2> depth;
            for (const auto p : xy) {
                const auto base=frontTrunk.sample(p,ellipseDepth(stockSection,p));
                auto mounted=std::max(frontChest[0].sample(p,base),frontChest[1].sample(p,base));
                if (!trim) {
                    mounted=std::max(mounted,frontChest[2].sample(p,base));
                    if (!art.chestPrimary) mounted=std::max(torso.edge(p,1,false),mounted);
                }
                depth[0].push_back(mounted+gap);
            }
            return depth;
        },anchors);
        if (!trim) panel.details["conforms_to_trunk"]=true;
        return panel;
    };
    if (topwear) supports.push_back(closePanel("Trunk garment",topwear));
    if (art.chestOuter && !art.dress) {
        const auto covered=topwear && std::all_of(art.chestOuter->names.begin(),art.chestOuter->names.end(),
            [&](const auto& name) {
                return std::find(topwear->names.begin(),topwear->names.end(),name)!=topwear->names.end();
            });
        if (!covered) supports.push_back(closePanel("Bodice outer surface",art.chestOuter));
    }
    if (art.chestTrim) panels.push_back(closePanel("Bodice trim and collar",art.chestTrim));
    if (art.neckTrim) {
        const auto& neck=parts.at("Neck");
        const AnteriorChart neckFront(neck.points,neck.faces);
        auto band=bodice.panel("Neck band",art.neckTrim,[&](auto xy,auto distance) {
            std::array<std::vector<double>,2> values;
            for (const auto p : xy) values[0].push_back(neckFront.sample(p,frontTrunk.sample(p,ellipseDepth(stockSection,p))));
            return values;
        },anchors);
        panels.push_back(std::move(band));
    }
    const auto join=[&](std::string name,MaskPtr front,MaskPtr rear,const FittedEnvelope& support,
        bool tight,bool sew,const GarmentBase* base,bool mirror=false) {
        const Relief a(front,support,1,tight,base,{},mirror,false),
            b(rear,support,-1,tight,base,{},mirror,false);
        auto volume=joinedShell(std::move(name),mergeMasks(std::array{front,rear}),a,b,"costume",sew);
        if (base) {
            volume.details["garment_base"]=base->group;
            volume.details["canonical_samples"]=base->examples.size();
        }
        return volume;
    };
    const auto paired=[&](std::string name,MaskPtr front,MaskPtr rear,const FittedEnvelope& support,
        bool tight,bool sew,const GarmentBase* base,bool mirror=false) {
        if (!front || !rear) return relief(std::move(name),front?front:rear,support,front?1:-1,
            tight,base,100.,"costume",{},false,mirror);
        const auto split=splitLayerOrder(front,support.referenceNames,model);
        if (split[0] && split[1]) {
            front=split[0];
            rear=mergeMasks(std::array{rear,split[1]});
        }
        return join(std::move(name),front,rear,support,tight,sew,base,mirror);
    };
    std::optional<std::size_t> skirtIndex;
    std::optional<AxialSection> skirtFrame;
    bool rearJoined=false;
    if (art.dress) {
        if (art.rearSkirt) {
            panels.push_back(join("Fitted dress",art.dress,art.rearSkirt,dress,true,true,&drape));
            rearJoined=true;
        }
        else panels.push_back(relief("Dress front",art.dress,dress,1,true,&drape,124.));
    } else if (art.skirt && art.hem) {
        const auto [kind,classEvidence]=skirtKind(*art.hem);
        if (kind=="drape") {
            auto hems=skirtWithSideDrapes(*art.skirt,art.rearSkirt.get(),{j.at("Thigh.L"),j.at("Thigh.R")});
            if (!hems.empty()) {
                auto volume=join("Skirt fitted shell",art.skirt,art.rearSkirt,dress,true,true,&drape);
                volume.details["circumferential_skirt"]=true;
                volume.details["skirt_construction"]="skirt with side drapes";
                for (const auto& item : hems) volume.details[item.key()]=item.value();
                skirtIndex=supports.size();
                supports.push_back(std::move(volume));
                rearJoined=true;
            } else {
                const FittedEnvelope hip(std::array{MeshView{hips.points,hips.faces}},art.torso->names);
                auto volume=relief("Skirt front wrap",art.skirt,hip,1,true,&drape,62.);
                clearWrap(volume,hips,62.);
                skirtIndex=supports.size();
                supports.push_back(std::move(volume));
            }
        } else {
            skirtIndex=supports.size();
            const auto support=joinedSurface(std::array{&parts.at("Lower Hip"),&parts.at("Upper Leg.L"),
                &parts.at("Upper Leg.R")});
            auto [shell,section]=skirtShell(art.skirt,art.hem,art.waistband,garments.at(kind),
                parts.at("Lower Hip"),support.points,art.torso->image.width);
            supports.push_back(std::move(shell));
            skirtFrame=std::move(section);
        }
    }
    if (apron) {
        SupportDepth outer;
        std::optional<FittedEnvelope> skirtSupport;
        if (skirtIndex) {
            const auto& skirt=supports[*skirtIndex];
            skirtSupport.emplace(std::array{MeshView{skirt.points,skirt.faces}},skirt.mask->names);
            outer=[&](XY p,int side){return side*skirtSupport->bodyDepth(p,side);};
        }
        panels.push_back(relief("Apron overlay",apron,dress,1,true,nullptr,124.,"costume",outer));
    }
    if (art.corset) {
        std::vector<double> lengths;
        const auto anatomical=meshViews(parts,{"Neck","Torso","Lower Hip","Breasts.L","Breasts.R",
            "Upper Leg.L","Upper Leg.R","Lower Leg.L","Lower Leg.R","Upper Arm.L","Upper Arm.R",
            "Lower Arm.L","Lower Arm.R"});
        for (const auto& part : anatomical) for (const auto [a,b,c] : part.faces) {
            const auto p=part.points[a],q=part.points[b];
            const auto distance=std::hypot(p[0]-q[0],p[1]-q[1],p[2]-q[2]);
            if (distance*model.frame.scale>std::numeric_limits<double>::epsilon()) lengths.push_back(distance);
        }
        const auto spacing=std::max(1.,median(std::move(lengths))/3.);
        const FittedEnvelope corsetSupport(meshViews(parts,{"Torso","Lower Hip","Breasts.L","Breasts.R",
            "Upper Leg.L","Upper Leg.R"}),{});
        supports.push_back(maskVolume("Fitted corset",art.corset,"costume",[&](auto xy,auto distance) {
            std::array<std::vector<double>,2> out;
            for (const auto p : xy) for (const auto sign : {1,-1}) {
                auto depth=sign*corsetSupport.edge(p,sign,false);
                for (const auto x : {-1,0,1}) for (const auto y : {-1,0,1})
                    depth=std::max(depth,corsetSupport.bodyDepth({p[0]+x*spacing,p[1]+y*spacing},sign));
                out[sign<0].push_back(sign*(depth+spacing));
            }
            return out;
        },124.,contourAlpha));
        supports.back().details["attachment"]="closed corset around the constrained torso";
        if (art.fittedBodice) {
            supports.back().details["conforms_to_trunk"]=true;
            supports.back().details["wraps_trunk"]=true;
        }
        supports.back().details["clearance_px"]=spacing;
    }
    const auto isJacketShell=[](std::string_view name) {
        return name.starts_with("Jacket side.") || name.starts_with("Jacket body");
    };
    Surfaces jacketShells;
    for (const auto& [name,mask] : art.panels) {
        core::processing::ngCheckpoint();
        if (!isJacketShell(name)) continue;
        const auto rear=name.ends_with(" rear");
        const auto shell=rear ? name.substr(0,name.size()-5) : name;
        const auto front=art.panels.find(shell), back=art.panels.find(shell+" rear");
        if (rear && front!=art.panels.end()) continue;
        auto panel=paired(shell,front!=art.panels.end()?front->second:MaskPtr{},
            back!=art.panels.end()?back->second:MaskPtr{},torso,false,true,&drape,shell.ends_with(".R"));
        panel.details["garment_role"]="jacket";
        if (shell.ends_with(".L") || shell.ends_with(".R")) panel.details["model_side"]=shell.substr(shell.size()-1);
        jacketShells.emplace(name,std::move(panel));
    }
    const auto hood=art.panels.find("Hood front"),hoodBack=art.panels.find("Hood back");
    if (hood!=art.panels.end() || hoodBack!=art.panels.end()) {
        const auto front=hood!=art.panels.end()?hood->second:MaskPtr{};
        const auto rear=hoodBack!=art.panels.end()?hoodBack->second:MaskPtr{};
        const auto paintedOverlap=[](const MaskPtr& a,const MaskPtr& b) {
            if (!a || !b) return false;
            const auto x0=std::max(a->box[0],b->box[0]),x1=std::min(a->box[2],b->box[2]);
            const auto y0=std::max(a->box[1],b->box[1]),y1=std::min(a->box[3],b->box[3]);
            const auto alpha=[](const Mask& mask,int x,int y) {
                return mask.image.rgba[((y-mask.box[1])*mask.image.width+x-mask.box[0])*4+3];
            };
            for (int y=y0;y<y1;++y) for (int x=x0;x<x1;++x)
                if (alpha(*a,x,y)>=contourAlpha*255. && alpha(*b,x,y)>=contourAlpha*255.) return true;
            return false;
        };
        auto views=meshViews(parts,{"Neck","Torso"});
        std::vector<std::string> layerReference;
        boost::json::array attachmentSupport;
        for (const auto& [name,shell] : jacketShells) {
            if (!paintedOverlap(front,shell.mask) && !paintedOverlap(rear,shell.mask)) continue;
            views.push_back({shell.points,shell.faces});
            layerReference.insert(layerReference.end(),shell.mask->names.begin(),shell.mask->names.end());
            attachmentSupport.emplace_back(shell.name);
        }
        if (layerReference.empty()) layerReference=mergeMasks(std::array{art.neck,art.torso})->names;
        const FittedEnvelope support(views,std::move(layerReference));
        auto fittedHood=paired("Hood",front,rear,support,false,true,&drape);
        fittedHood.details["garment_role"]="hood";
        if (!attachmentSupport.empty()) fittedHood.details["attachment_support"]=std::move(attachmentSupport);
        panels.push_back(std::move(fittedHood));
    }
    const auto jacket=art.panels.find("Jacket ties"),jacketBack=art.panels.find("Jacket ties back");
    if (jacket!=art.panels.end() || jacketBack!=art.panels.end())
        panels.push_back(paired("Jacket ties",jacket!=art.panels.end()?jacket->second:MaskPtr{},
            jacketBack!=art.panels.end()?jacketBack->second:MaskPtr{},torso,false,false,nullptr));
    const SupportDepth skirtDepth=skirtFrame?SupportDepth{[&](XY p,int sign) {
        return ellipseDepth(*skirtFrame,p,sign>0);
    }}:SupportDepth{};
    if (art.rearSkirt && !rearJoined)
        panels.push_back(relief("Back garment panel",art.rearSkirt,torso,-1,false,&drape,84.,"added",
            skirtDepth,false,false,false));
    if (art.waistband && skirtFrame)
        panels.push_back(relief("Waistband",art.waistband,torso,1,true,nullptr,100.,"costume",
            skirtDepth,false,false,false));
    if (skirtIndex && (art.skirtStrap || art.rearSkirtStrap)) {
        const auto& skirt=supports[*skirtIndex];
        const FittedEnvelope envelope(std::array{MeshView{skirt.points,skirt.faces}},skirt.mask->names);
        for (const int side : {1,-1}) {
            const auto& strap=side>0 ? art.skirtStrap : art.rearSkirtStrap;
            if (!strap) continue;
            const SupportDepth outer=[&](XY p,int sign) { return sign*envelope.bodyDepth(p,sign); };
            panels.push_back(relief(side>0 ? "Skirt strap front" : "Skirt strap back",strap,torso,
                side,true,nullptr,100.,"costume",outer,false,false,false));
        }
    }
    if (art.frills.size()==1 && skirtFrame && art.skirt)
        panels.push_back(fittedFrill(art.frills.front(),*skirtFrame));
    else for (std::size_t i=0;i<art.frills.size();++i)
        panels.push_back(relief("Skirt frill tier "+std::to_string(i+1),art.frills[i],torso,
            1,false,&drape,124.,"costume",skirtDepth));
    if (art.hipCover) {
        const FittedEnvelope support(std::array{MeshView{hips.points,hips.faces}},art.torso->names);
        panels.push_back(relief("Fitted hip garment",art.hipCover,support,1,true,&drape,124.));
    }
    const auto headDatum=j.at("Head")[2]*.20*head.details.at("sagittal_scale").to_number<double>()+
        head.details.at("head_depth_offset_px").to_number<double>();
    const auto scalpCenter=skull.slices.at((skull.slices.rows().front()+skull.slices.rows().back())*.5)[2];
    for (const auto& [name,mask] : art.panels) {
        core::processing::ngCheckpoint();
        if (name.starts_with("Hood") || name.starts_with("Jacket ties")) continue;
        if (isJacketShell(name)) {
            if (const auto fitted=jacketShells.find(name);fitted!=jacketShells.end())
                panels.push_back(std::move(fitted->second));
            continue;
        }
        if (name.starts_with("Animal ear.")) {
            panels.push_back(fittedAppendage(name,mask,garments.at("ear"),head.points,
                {(mask->box[0]+mask->box[2])*.5,j.at("Head")[1]}));
            continue;
        }
        if (name.starts_with("Human ear.")) {
            panels.push_back(humanEar(name,mask,head.points,headDatum));
            continue;
        }
        if (name=="Tail fitted volume") {
            const auto p=j.at("Pelvis");
            panels.push_back(fittedAppendage(name,mask,garments.at("tail"),parts.at("Lower Hip").points,
                {p[0],p[1]},skirtFrame?&*skirtFrame:nullptr));
            continue;
        }
        if (name.starts_with("Leg ribbon.")) {
            const auto suffix=name.substr(10,2);
            const auto front=art.panels.find("Leg ribbon"+suffix);
            const auto rear=art.panels.find("Leg ribbon"+suffix+" rear");
            if (name.ends_with(" rear") && front!=art.panels.end()) continue;
            const FittedEnvelope leg(meshViews(parts,{"Upper Leg"+suffix,"Lower Leg"+suffix}),
                art.trunk.legs[suffix==".L"?0:1].mask?art.trunk.legs[suffix==".L"?0:1].mask->names:mask->names);
            panels.push_back(paired("Leg ribbon"+suffix,front!=art.panels.end()?front->second:MaskPtr{},
                rear!=art.panels.end()?rear->second:MaskPtr{},leg,true,false,nullptr,suffix==".R"));
            continue;
        }
        if (name.starts_with("Side skirt") || name.starts_with("Skirt side")) {
            const auto reference=art.hem?art.hem:art.skirt?art.skirt:mask;
            const auto [front,rear]=splitLayerOrder(mask,reference->names,model);
            const auto zone=name.starts_with("Side skirt")?"added":"costume";
            const auto resolution=name.starts_with("Side skirt")?85.:100.;
            const auto mirror=name.ends_with(".R");
            if (front) panels.push_back(relief(name,front,torso,1,false,&drape,resolution,zone,
                skirtDepth,false,mirror,true));
            if (rear) panels.push_back(relief(name+(front?" rear":""),rear,torso,-1,false,&drape,resolution,
                zone,skirtDepth,false,mirror,true));
            continue;
        }
        if (name=="Waist accessories") {
            const auto width=double(art.torso->image.width);
            auto volume=attachedVolume(name,mask,"costume",[&](XY xy) {
                const auto base=frontTrunk.sample(xy,ellipseDepth(stockSection,xy));
                return skirtFrame?std::max(ellipseDepth(*skirtFrame,xy),base)+.035*width:base;
            },.047*width,76.);
            emit(std::move(volume));
            continue;
        }
        if (name=="Waist ribbon") {
            panels.push_back(relief(name,mask,torso,1,false,nullptr,100.,"costume",
                skirtDepth,false,false,false));
            continue;
        }
        const auto hair=name=="Back hair volume";
        const auto rearLocks=name=="Rear side locks";
        const auto atHead=hair || rearLocks || name=="Fringe and side locks" || name=="Head accessories";
        const auto wing=name.starts_with("Wing.");
        const auto sign=hair || rearLocks || wing?-1:1;
        const auto skirt=name.starts_with("Side skirt") || name.starts_with("Skirt side") ||
            name=="Skirt frill" || name=="Waist accessories";
        const SupportDepth seat=hair || rearLocks?SupportDepth{[&](XY p,int side) {
            const auto end=skull.slices.rows().back(),first=skull.slices.rows().front();
            return mix(scalpCenter,std::min(torso.edge(p,side),scalpCenter),ease((p[1]-end)/(end-first)));
        }}:skirt?skirtDepth:SupportDepth{};
        const auto resolution=wing?124.:hair?84.:name=="Fringe and side locks"?90.:
            name=="Head accessories"?65.:100.;
        auto part=relief(name,mask,atHead?skull:torso,sign,name=="Head accessories",
            atHead?nullptr:&drape,resolution,atHead?"head":wing?"added":"costume",seat,hair || rearLocks,
            name.ends_with(".R"),wing);
        if (atHead) emit(std::move(part));
        else panels.push_back(std::move(part));
    }
    placeInRestView(head,art.faceView);
    result.meshes.insert(result.meshes.begin(),fittedMesh(std::move(head),model.frame));
    const std::string rgb="#"+[] (RGB c) {
        constexpr std::string_view hex="0123456789abcdef";
        std::string text;
        for (const auto value : c) { text+=hex[value>>4]; text+=hex[value&15]; }
        return text;
    }(color);
    for (auto& [name,part] : parts) {
        if (!name.starts_with("Palm.") && name.find("Finger.")==std::string::npos &&
            !name.starts_with("Thumb.") && !name.starts_with("Foot."))
            textureSkin(part);
        // Some illustrations paint sleeves, gloves or stockings on the limb
        // itself. Leave uncovered limbs on their existing local contour path.
        if (part.zone=="anatomy" && part.mask &&
            std::ranges::find(art.integratedClothing,part.mask)!=art.integratedClothing.end())
            part.details["integrated_clothing"]=true;
        part.details["body_preview_color"]=rgb;
        emit(std::move(part));
    }
    Artwork artwork;
    LayerRanks ranks;
    const auto appendArtwork=[&](const NeutralLayer& layer) {
        if (!layer.active) return;
        const auto& mask=*layer.mask;
        if (const auto rank=model.drawOrder.find(artworkKey(mask.names.front()));rank!=model.drawOrder.end())
            ranks[mask.names.front()]=rank->second;
        artwork.layers.push_back({mask.names.front(),mask.box,mask.image});
    };
    if (model.composite.width) for (const auto& layer : model.layers) appendArtwork(layer);
    else for (auto i=model.layers.rbegin();i!=model.layers.rend();++i) appendArtwork(*i);
    ArtworkOrder order(artwork,std::move(ranks));
    layerGarments(panels,supports,order);
    for (auto& volume : supports) emit(std::move(volume));
    for (auto& volume : panels) emit(std::move(volume));
    for (auto& [slot,p] : result.bodyJoints) p[2]=bodyView.depth(p);
    if (views) *views={bodyView,art.faceView};
    return result;
}
}
}

FittedBody detail::fitRigSnapshot(std::span<const std::uint8_t> inx,const RigSources& sources) {
    RestViews views;
    return fitRigSnapshot(inx,sources,views);
}

FittedBody detail::fitRigSnapshot(std::span<const std::uint8_t> inx,const RigSources& sources,RestViews& views) {
    return fitNeutral(ngM40BodySurfaceTemplate(),readNeutralModel(inx,nullptr,&sources),
        readGarments(ngM40GarmentLibrary()),nullptr,&views);
}

FittedBody ngFitBody3d(const Template& model,std::span<const std::uint8_t> inx,std::string_view garmentJson,
    const FaceMesh* adjustedHead,const SourceArtwork* artwork) {
    return detail::fitNeutral(model,detail::readNeutralModel(inx,artwork),detail::readGarments(garmentJson),adjustedHead);
}

std::string ngInferBody3dGarments(const Template& model,std::span<const GarmentTrainingModel> examples) {
    return detail::inferGarmentLibrary(model,examples);
}
}
