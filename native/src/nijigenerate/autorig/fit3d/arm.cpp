#include "arm.hpp"

#include "artwork.hpp"
#include <boost/json/array.hpp>
#include <stdexcept>

namespace nijigenerate::autorig::fit3d::detail {
namespace {
XY direction(XYZ a,XYZ b) {
    const auto n=std::max(1.e-12,std::hypot(b[0]-a[0],b[1]-a[1]));
    return {(b[0]-a[0])/n,(b[1]-a[1])/n};
}

double project(XYZ point,XY direction,XYZ origin={}) {
    return (point[0]-origin[0])*direction[0]+(point[1]-origin[1])*direction[1];
}

std::function<XYZ(XYZ)> armFrame(XYZ a,XYZ b,XYZ begin,XYZ end,double width,double proximal,double depth) {
    const auto source=direction(a,b),target=direction(begin,end);
    const XY sourceNormal{source[1],-source[0]},targetNormal{target[1],-target[0]};
    const auto length=std::max(1.e-12,std::hypot(b[0]-a[0],b[1]-a[1]));
    return [=](XYZ p) {
        const auto along=project(p,source,a)/length;
        const auto lateral=project(p,sourceNormal,a)*mix(proximal,width,ease(along));
        return XYZ{mix(begin[0],end[0],along)+lateral*targetNormal[0],
            mix(begin[1],end[1],along)+lateral*targetNormal[1],
            mix(begin[2],end[2],along)+(p[2]-mix(a[2],b[2],along))*depth};
    };
}

boost::json::object sectionScale(const Surface& stock,XYZ a,XYZ b,XYZ begin,XYZ end,
    const Mask* anatomy,const Mask* sleeve,double baseline) {
    if (!anatomy) return {{"width_scale",baseline},{"samples",0}};
    const auto source=direction(a,b),target=direction(begin,end);
    const XY sourceNormal{source[1],-source[0]},targetNormal{target[1],-target[0]};
    std::vector<XYZ> points;
    for (const auto p : stock.points) points.push_back({project(p,sourceNormal),project(p,source),p[2]});
    std::vector<double> rows;
    std::vector<XY> centers;
    for (const auto t : linspace(.2,.8,19)) {
        rows.push_back(mix(project(a,source),project(b,source),t));
        centers.push_back({mix(begin[0],end[0],t),mix(begin[1],end[1],t)});
    }
    const M40Slices profile(std::array{MeshView{points,stock.faces}},rows);
    double maximum=0.;
    for (const auto y : rows) maximum=std::max(maximum,profile.at(y)[1]);
    const auto edges=observedSections(*anatomy,centers,std::vector<XY>(rows.size(),targetNormal),3.*maximum*baseline);
    std::vector<double> ratios;
    for (std::size_t i=0;i<rows.size();++i) {
        const auto [l,r]=edges[i];
        const auto edge=[&](double t) {return XY{centers[i][0]+targetNormal[0]*t,centers[i][1]+targetNormal[1]*t};};
        if (std::isfinite(l) && r>l && anatomy->contains(centers[i]) &&
            (!sleeve || (!sleeve->contains(edge(l)) && !sleeve->contains(edge(r)))))
            ratios.push_back((r-l)/(2.*profile.at(rows[i])[1]));
    }
    boost::json::array sourceLayers;
    for (const auto& name : anatomy->names) sourceLayers.emplace_back(name);
    return {{"width_scale",ratios.size()>=3?median(ratios):baseline},{"samples",ratios.size()},
        {"source_layers",std::move(sourceLayers)}};
}

double meshStep(const Surface& surface) {
    std::vector<double> lengths;
    for (const auto [a,b,c] : surface.faces) {
        const auto p=surface.points[a],q=surface.points[b];
        const auto distance=std::hypot(p[0]-q[0],p[1]-q[1],p[2]-q[2]);
        if (distance>0.) lengths.push_back(distance);
    }
    return median(std::move(lengths));
}

void clearFlank(Surface& arm,std::span<Surface* const> body,const Surface& stockArm,const Surface& stockBody,
    const TrunkRegistration& trunk,double stockShoulder,double shoulder,double clearance,double sign) {
    const auto target=joinedSurface(body);
    const M40Slices armRows(std::array{MeshView{arm.points,arm.faces}}),
        bodyRows(std::array{MeshView{target.points,target.faces}});
    const auto first=std::max({shoulder,armRows.rows().front(),bodyRows.rows().front()});
    const auto last=std::min(armRows.rows().back(),bodyRows.rows().back());
    if (first>=last) return;
    const M40Slices priorArm(std::array{MeshView{stockArm.points,stockArm.faces}}),
        priorBody(std::array{MeshView{stockBody.points,stockBody.faces}});
    const auto detached=std::find_if(priorArm.rows().begin(),priorArm.rows().end(),[&](double y) {
        const auto a=priorArm.at(y),b=priorBody.at(y);
        return y>=stockShoulder && sign*(a[0]-b[0])-a[1]-b[1]>0.;
    });
    if (detached==priorArm.rows().end()) return;
    const auto armpit=trunk.height(*detached);
    const auto rows=linspace(first,last,121);
    std::vector<double> correction;
    for (const auto y : rows) {
        const auto a=armRows.at(y),b=bodyRows.at(y);
        const auto gap=sign*(a[0]-b[0])-a[1]-b[1];
        correction.push_back(std::max(0.,clearance-gap)*ease((y-shoulder)/std::max(armpit-shoulder,clearance)));
    }
    auto padded=correction;
    constexpr std::array weights{1.,8.,28.,56.,70.,56.,28.,8.,1.};
    for (int i=0;i<static_cast<int>(rows.size());++i) {
        double smooth=0.;
        for (int k=-4;k<=4;++k)
            smooth+=weights[k+4]*padded[std::clamp(i+k,0,static_cast<int>(rows.size())-1)]/256.;
        correction[i]=std::max(correction[i],smooth);
    }
    for (auto& p : arm.points) if (first<=p[1] && p[1]<=last)
        p[0]+=sign*interpolate(p[1],rows,correction);
}
}

ArmFit fitArm(const Template& stock,const M40TemplateFit& fitter,const TrunkRegistration& trunk,
    const Joints& bones,char side,MaskPtr anatomy,MaskPtr sleeve,MaskPtr hand,MaskPtr skin,
    std::span<Surface* const> body,std::optional<XY> handAnchor) {
    const auto suffix=std::string(".")+side;
    const std::array labels{"Upper Arm"+suffix,"Lower Arm"+suffix,"Palm"+suffix};
    const std::array pivots{stock.parts.at(labels[0]).pivot,stock.parts.at(labels[1]).pivot,
        stock.parts.at(labels[2]).pivot};
    ArmFit result;
    result.joints={trunk.warp(pivots[0]),bones.at("Forearm"+suffix),bones.at("Hand"+suffix)};
    for (std::size_t i=1;i<result.joints.size();++i)
        result.joints[i][2]=result.joints[0][2]+(pivots[i][2]-pivots[0][2])*trunk.scale();
    if (handAnchor) {
        result.joints[2][0]=(*handAnchor)[0];
        result.joints[2][1]=(*handAnchor)[1];
    } else if (hand) {
        const auto center=alphaCenter(*hand);
        auto& wrist=result.joints[2];
        if (std::hypot(wrist[0]-center[0],wrist[1]-center[1])>
            .62*std::hypot(hand->box[2]-hand->box[0],hand->box[3]-hand->box[1])) {
            wrist[0]=mix(wrist[0],center[0],.75);
            wrist[1]=mix(wrist[1],center[1],.75);
        }
    }
    Surface guide;
    guide.zone="anatomy";
    guide.mask=anatomy?anatomy:skin;
    if (!anatomy) guide.solidRgb=dominantColor(skin->image);
    std::array<Surface,2> original;
    std::array<boost::json::object,2> width;
    for (std::size_t i=0;i<2;++i) {
        original[i]=fitter.makeSurface(labels[i],labels[i],stock.parts.at(labels[i]).vertices,guide);
        width[i]=sectionScale(original[i],pivots[i],pivots[i+1],result.joints[i],result.joints[i+1],
            anatomy.get(),sleeve.get(),trunk.scale());
    }
    const auto arm=armFrame(pivots[0],pivots[1],result.joints[0],result.joints[1],
        width[0].at("width_scale").to_number<double>(),trunk.shoulderScale(),trunk.scale());
    const auto lowerScale=width[1].at("width_scale").to_number<double>();
    const auto forearm=armFrame(pivots[1],pivots[2],result.joints[1],result.joints[2],
        lowerScale,lowerScale,trunk.scale());
    result.forearmWarp=forearm;
    const auto u=direction(pivots[0],pivots[1]),v=direction(pivots[1],pivots[2]);
    const auto elbow=direction({},XYZ{u[0]+v[0],u[1]+v[1],0.});
    double first=inf,last=-inf,capTop=inf;
    for (const auto p : original[1].points) first=std::min(first,project(p,elbow,pivots[1]));
    for (const auto p : original[0].points) {
        last=std::max(last,project(p,elbow,pivots[1]));
        capTop=std::min(capTop,p[1]);
    }
    const auto shoulder=pivots[0][1],chest=stock.parts.at("Breasts"+suffix).pivot[1];
    for (std::size_t i=0;i<2;++i) {
        std::vector<XYZ> points;
        for (const auto p : original[i].points) {
            auto mapped=skinBetween(arm(p),forearm(p),project(p,elbow,pivots[1]),first,last);
            if (!i) {
                auto seated=trunk.warp(p);
                seated[0]+=p[0]*(trunk.shoulderScale()-trunk.scale())*ease((p[1]-shoulder)/(chest-shoulder));
                mapped=skinBetween(seated,mapped,p[1],shoulder,shoulder+2.*(shoulder-capTop));
            }
            points.push_back(mapped);
        }
        const auto root=result.joints[0];
        result.parts[i]=fitter.makeSurface(labels[i],labels[i],std::move(points),guide,
            {{"arm_section_fit",width[i]},{"shoulder_socket_px",boost::json::array{root[0],root[1],root[2]}}});
    }
    const auto stockTorso=fitter.makeSurface("Torso","Torso",stock.parts.at("Torso").vertices,guide);
    const auto outer=[&](const Surface& part,double y) {
        const M40Slices section(std::array{MeshView{part.points,part.faces}},{y});
        const auto [center,radius,depth]=section.at(y);
        return (side=='L'?center:-center)+radius;
    };
    const auto shoulderY=trunk.height(shoulder);
    const auto expected=(outer(original[0],shoulder)-outer(stockTorso,shoulder))*trunk.shoulderScale();
    const auto fittedMargin=outer(result.parts[0],shoulderY)-outer(*body.front(),shoulderY);
    if (expected>0. && fittedMargin<expected*.5)
        throw std::invalid_argument(suffix+" upper arm is buried inside the fitted shoulder");
    result.parts[0].details["shoulder_outer_margin_px"]=boost::json::object{
        {"m40_scaled",expected},{"fitted",fittedMargin}};
    std::array source{&original[0],&original[1]};
    std::array fitted{&result.parts[0],&result.parts[1]};
    const auto stockArm=joinedSurface(source);
    auto torso=stockTorso;
    auto hip=fitter.makeSurface("Lower Hip","Lower Hip",stock.parts.at("Lower Hip").vertices,guide);
    auto joined=joinedSurface(fitted);
    clearFlank(joined,body,stockArm,joinedSurface(std::array{&torso,&hip}),trunk,shoulder,
        result.joints[0][1],meshStep(result.parts[0])*.7,side=='L'?1.:-1.);
    if (anatomy || sleeve) {
        std::vector<const Mask*> masks;
        if (anatomy) masks.push_back(anatomy.get());
        if (sleeve) masks.push_back(sleeve.get());
        double start=inf,end=-inf;
        for (const auto* mask : masks) { start=std::min(start,double(mask->box[1])); end=std::max(end,double(mask->box[3])); }
        end=std::min(end,result.joints[2][1]);
        const auto step=meshStep(joined);
        fitArtworkOutline(joined,masks,start,end,[&](double y) {
            return ease((y-start)/(2.*step))*ease((end-y)/(2.*step));
        },sleeve?std::optional{step*.33}:std::nullopt);
        boost::json::array names;
        for (const auto* mask : masks) for (const auto& name : mask->names) names.emplace_back(name);
        for (auto& part : result.parts) part.details["projected_arm_outline_layers"]=names;
    }
    distributePoints(joined,fitted);
    return result;
}
}
