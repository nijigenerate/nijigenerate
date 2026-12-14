#include "template_fit.hpp"

#include <numeric>
#include <set>
#include <stdexcept>

namespace nijigenerate::autorig::fit3d::detail {
namespace {
std::vector<Triangle> faces(const Part& part) {
    std::vector<Triangle> result;
    for (const auto& primitive : part.primitives)
        result.insert(result.end(),primitive.triangles.begin(),primitive.triangles.end());
    return result;
}

XY unit(XY value) {
    const auto length=std::max(1.e-12,std::hypot(value[0],value[1]));
    return {value[0]/length,value[1]/length};
}

const Part& stockPart(const Template& model,std::string_view name) {
    const auto part=model.parts.find(name);
    if (part==model.parts.end()) throw std::invalid_argument("Missing M40 template part "+std::string(name));
    return part->second;
}
}

PartCuts cuts(const Part& part,XY axis) {
    const XY normal{axis[1],-axis[0]};
    PartCuts result;
    for (const auto p : part.vertices) {
        result.station.push_back(p[0]*axis[0]+p[1]*axis[1]);
        result.across.push_back(p[0]*normal[0]+p[1]*normal[1]);
    }
    const auto [lo,hi]=std::minmax_element(result.station.begin(),result.station.end());
    const auto low=*lo,length=*hi-low;
    for (auto& position : result.station) position=(position-low)/length;
    std::set<std::array<std::uint32_t,2>> edges;
    for (const auto& face : faces(part)) for (std::size_t i=0;i<3;++i) {
        const auto [a,b]=std::minmax(face[i],face[(i+1)%3]);
        edges.insert({a,b});
    }
    const auto levels=linspace(.007,.993,49);
    std::array<std::vector<double>,3> profile;
    for (const auto y : levels) {
        double xmin=inf,xmax=-inf,zmin=inf,zmax=-inf;
        for (const auto& [a,b] : edges) {
            if ((result.station[a]<=y)==(result.station[b]<=y)) continue;
            const auto t=(y-result.station[a])/(result.station[b]-result.station[a]);
            const auto x=mix(result.across[a],result.across[b],t);
            const auto z=mix(part.vertices[a][2],part.vertices[b][2],t);
            xmin=std::min(xmin,x); xmax=std::max(xmax,x);
            zmin=std::min(zmin,z); zmax=std::max(zmax,z);
        }
        profile[0].push_back((xmin+xmax)*.5);
        profile[1].push_back((xmax-xmin)*.5);
        profile[2].push_back((zmin+zmax)*.5);
    }
    for (const auto y : result.station)
        result.profile.push_back({interpolate(y,levels,profile[0]),interpolate(y,levels,profile[1]),
            interpolate(y,levels,profile[2])});
    return result;
}

XY M40TemplateFit::partAxis(std::string_view name) const {
    const auto& part=stockPart(model_,name);
    constexpr std::array<std::pair<std::string_view,std::string_view>,4> ends{{
        {"Upper Arm.","Lower Arm."},{"Lower Arm.","Palm."},
        {"Upper Leg.","Lower Leg."},{"Lower Leg.","Foot."}}};
    for (const auto [prefix,end] : ends) if (name.starts_with(prefix)) {
        const auto tip=stockPart(model_,std::string(end)+name.back()).pivot;
        return unit({tip[0]-part.pivot[0],tip[1]-part.pivot[1]});
    }
    if (name.find("Finger.")!=std::string_view::npos || name.starts_with("Thumb.")) {
        std::vector<double> distances;
        for (const auto p : part.vertices)
            distances.push_back(std::hypot(p[0]-part.pivot[0],p[1]-part.pivot[1]));
        auto sorted=distances;
        std::sort(sorted.begin(),sorted.end());
        const auto index=.82*(sorted.size()-1);
        const auto i=static_cast<std::size_t>(index);
        const auto threshold=mix(sorted[i],sorted[std::min(i+1,sorted.size()-1)],index-i);
        XY direction{};
        std::size_t count=0;
        for (std::size_t j=0;j<distances.size();++j) if (distances[j]>=threshold) {
            direction[0]+=part.vertices[j][0]-part.pivot[0];
            direction[1]+=part.vertices[j][1]-part.pivot[1];
            ++count;
        }
        return unit({direction[0]/count,direction[1]/count});
    }
    if (name.starts_with("Palm.")) return unit({name.back()=='L'?.38:-.38,1.});
    return {0.,1.};
}

Surface M40TemplateFit::makeSurface(std::string_view templateName,std::string name,std::vector<XYZ> points,
    const Surface& guide,const boost::json::object& details) const {
    const auto& part=stockPart(model_,templateName);
    Surface surface;
    surface.name=std::move(name); surface.points=std::move(points); surface.faces=faces(part);
    surface.mask=guide.mask; surface.zone=guide.zone; surface.solidRgb=guide.solidRgb;
    for (const auto& [i,j,k] : surface.faces) {
        const auto a=part.vertices[i],b=part.vertices[j],c=part.vertices[k];
        const XYZ u{b[0]-a[0],b[1]-a[1],b[2]-a[2]},v{c[0]-a[0],c[1]-a[1],c[2]-a[2]};
        const XYZ normal{u[1]*v[2]-u[2]*v[1],u[2]*v[0]-u[0]*v[2],u[0]*v[1]-u[1]*v[0]};
        surface.textured.push_back(normal[2]<-.03*std::hypot(normal[0],normal[1],normal[2]));
    }
    surface.details=guide.details;
    for (const auto& field : details) surface.details[field.key()]=field.value();
    surface.details["template_part"]=templateName;
    surface.details["template_vertices"]=part.vertices.size();
    surface.details["template_triangles"]=surface.faces.size();
    surface.details["template_sha256"]=model_.sourceSha256;
    return surface;
}

Surface M40TemplateFit::fit(std::string_view templateName,const Surface& guide,XY interval,std::string name) {
    const auto& part=stockPart(model_,templateName);
    if (!guide.sections) throw std::invalid_argument(guide.name+" has no fitting chart");
    const auto axis=partAxis(templateName);
    const auto key=std::tuple(std::string(templateName),axis[0],axis[1]);
    auto [entry,inserted]=profiles_.try_emplace(key);
    if (inserted) entry->second=cuts(part,axis);
    const auto& chart=entry->second;
    std::vector<SectionSample> samples;
    std::vector<double> referenceWidth,fittedWidth;
    double weight=0.,centerDepth=0.;
    for (std::size_t i=0;i<chart.station.size();++i) {
        const auto t=chart.station[i];
        samples.push_back(guide.sections->at(mix(interval[0],interval[1],t)));
        const auto [_,width,z]=chart.profile[i];
        weight+=width;
        centerDepth+=z*width;
        if (t>=.22 && t<=.76) {
            referenceWidth.push_back(width);
            fittedWidth.push_back(samples.back().radius);
        }
    }
    centerDepth/=weight;
    const auto typical=median(std::move(referenceWidth));
    const auto scale=std::max(1.,median(std::move(fittedWidth))/std::max(typical,1.e-6));
    std::vector<XYZ> points;
    for (std::size_t i=0;i<chart.station.size();++i) {
        const auto section=samples[i];
        const auto [center,width,_]=chart.profile[i];
        const auto relative=std::clamp((chart.across[i]-center)/std::max(width,typical*.10),-1.13,1.13);
        points.push_back({section.center[0]+section.normal[0]*relative*section.radius,
            section.center[1]+section.normal[1]*relative*section.radius,
            section.depth+(part.vertices[i][2]-centerDepth)*scale});
    }
    return makeSurface(templateName,name.empty()?std::string(templateName):std::move(name),std::move(points),guide,
        {{"m40_sagittal_scale_px_per_m",std::nearbyint(scale*10000.)/10000.}});
}
}
