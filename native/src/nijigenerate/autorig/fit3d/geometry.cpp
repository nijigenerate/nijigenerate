#include "geometry.hpp"

#include <boost/json/array.hpp>
#include <boost/json/serialize.hpp>
#include <map>
#include <numbers>
#include <set>
#include <stdexcept>

namespace nijigenerate::autorig::fit3d {
bool Mask::contains(XY point) const {
    const auto x=std::floor(point[0]-box[0]), y=std::floor(point[1]-box[1]);
    if (!(x>=0. && y>=0. && x<image.width && y<image.height)) return false;
    return image.rgba[4*(static_cast<std::size_t>(y)*image.width+static_cast<std::size_t>(x))+3]>=88;
}
}

namespace nijigenerate::autorig::fit3d::detail {
namespace {
XYZ cross(XYZ a,XYZ b) {
    return {a[1]*b[2]-a[2]*b[1],a[2]*b[0]-a[0]*b[2],a[0]*b[1]-a[1]*b[0]};
}
XYZ sub(XYZ a,XYZ b) { return {a[0]-b[0],a[1]-b[1],a[2]-b[2]}; }
}

XYZ projectPoint(XYZ source,Frame frame) {
    return {(source[0]-frame.centerX)*frame.scale,(frame.floor-source[1])*frame.scale,
        source[2]*frame.scale};
}

std::vector<XYZ> normals(std::span<const XYZ> points,std::span<const Triangle> faces) {
    std::vector<XYZ> result(points.size());
    for (std::size_t corner=0;corner<3;++corner) for (const auto& [a,b,c] : faces) {
        const Triangle face{a,b,c};
        const auto n=cross(sub(points[b],points[a]),sub(points[c],points[a]));
        for (std::size_t axis=0;axis<3;++axis) result[face[corner]][axis]+=n[axis];
    }
    for (auto& n : result) {
        const auto norm=std::max(1.e-20,std::hypot(n[0],n[1],n[2]));
        for (auto& value : n) value/=norm;
    }
    return result;
}

FittedMesh fittedMesh(Surface surface,Frame frame) {
    if (!surface.solidRgb && surface.uv.empty()) {
        if (!surface.mask) throw std::invalid_argument("No source artwork for "+surface.name);
        const auto& mask=*surface.mask;
        surface.uv.reserve(surface.points.size());
        for (const auto p : surface.points)
            surface.uv.push_back({std::clamp((p[0]-mask.box[0])/mask.image.width,0.,1.),
                std::clamp((p[1]-mask.box[1])/mask.image.height,0.,1.)});
    }
    for (auto& point : surface.points) point=projectPoint(point,frame);
    if (!surface.reverseRgb) {
        double signedVolume=0.;
        for (const auto& [a,b,c] : surface.faces) {
            const auto n=cross(surface.points[b],surface.points[c]);
            for (std::size_t axis=0;axis<3;++axis) signedVolume+=surface.points[a][axis]*n[axis];
        }
        if (std::abs(signedVolume/6.)<1.e-12 && !surface.details.contains("joined_skin_patch"))
            throw std::invalid_argument("No closed volume for "+surface.name);
        if (signedVolume<0. && !surface.details.contains("template_part"))
            for (auto& face : surface.faces) std::reverse(face.begin(),face.end());
    }
    if (surface.normals.empty()) {
        if (surface.solidRgb) surface.normals=normals(surface.points,surface.faces);
        else {
            std::vector<Triangle> faces;
            faces.reserve(surface.faces.size());
            for (const bool front : {true,false})
                for (std::size_t i=0;i<surface.faces.size();++i)
                    if (bool(surface.textured[i])==front) faces.push_back(surface.faces[i]);
            surface.normals=normals(surface.points,faces);
        }
    }
    return {.name=std::move(surface.name),.zone=std::move(surface.zone),.points=std::move(surface.points),
        .normals=std::move(surface.normals),.uv=std::move(surface.uv),.faces=std::move(surface.faces),
        .textured=std::move(surface.textured),.mask=std::move(surface.mask),.frontMask=std::move(surface.frontMask),
        .reverseMask=std::move(surface.reverseMask),.solidRgb=surface.solidRgb,.reverseRgb=surface.reverseRgb,
        .cutout=surface.cutout,.metadata=boost::json::serialize(surface.details)};
}

double quantile(std::vector<double> values,double fraction) {
    std::sort(values.begin(),values.end());
    const auto position=fraction*(values.size()-1);
    const auto i=static_cast<std::size_t>(position);
    return mix(values[i],values[std::min(i+1,values.size()-1)],position-i);
}

AnteriorChart::AnteriorChart(std::span<const XYZ> points,std::span<const Triangle> faces)
    : grid_((cells_+1)*(cells_+1),-inf) {
    if (points.empty()) throw std::invalid_argument("Cannot build a depth chart for an empty surface");
    XY high{points.front()[0],points.front()[1]};
    low_=high;
    for (const auto& point : points) {
        for (std::size_t axis=0;axis<2;++axis) {
            low_[axis]=std::min(low_[axis],point[axis]);
            high[axis]=std::max(high[axis],point[axis]);
        }
    }
    std::vector<XY> pixel;
    pixel.reserve(points.size());
    for (std::size_t axis=0;axis<2;++axis) span_[axis]=std::max(high[axis]-low_[axis],1.e-9);
    for (const auto& point : points) {
        pixel.push_back({(point[0]-low_[0])/span_[0]*cells_,(point[1]-low_[1])/span_[1]*cells_});
    }
    for (const auto& face : faces) {
        const auto a=pixel[face[0]], b=pixel[face[1]], c=pixel[face[2]];
        const XY v{b[0]-a[0],b[1]-a[1]}, w{c[0]-a[0],c[1]-a[1]};
        const auto determinant=v[0]*w[1]-v[1]*w[0];
        if (std::abs(determinant)<1.e-8) continue;
        const auto x0=std::max(0,int(std::floor(std::min({a[0],b[0],c[0]}))));
        const auto y0=std::max(0,int(std::floor(std::min({a[1],b[1],c[1]}))));
        const auto x1=std::min(cells_,int(std::ceil(std::max({a[0],b[0],c[0]}))));
        const auto y1=std::min(cells_,int(std::ceil(std::max({a[1],b[1],c[1]}))));
        const auto z0=points[face[0]][2], z1=points[face[1]][2], z2=points[face[2]][2];
        for (auto y=y0;y<=y1;++y) {
            for (auto x=x0;x<=x1;++x) {
                const auto vx=((x-a[0])*w[1]-(y-a[1])*w[0])/determinant;
                const auto wx=(v[0]*(y-a[1])-v[1]*(x-a[0]))/determinant;
                if (vx < -1.e-6 || wx < -1.e-6 || vx+wx > 1.000001) continue;
                auto& depth=grid_[y*(cells_+1)+x];
                depth=std::max(depth,z0+vx*(z1-z0)+wx*(z2-z0));
            }
        }
    }
}

double AnteriorChart::sample(XY position,double fallback) const {
    const auto x=(position[0]-low_[0])/span_[0]*cells_, y=(position[1]-low_[1])/span_[1]*cells_;
    if (!(x>=0. && x<=cells_ && y>=0. && y<=cells_)) return fallback;
    const auto a=std::min(int(std::floor(x)),cells_-1);
    const auto b=std::min(int(std::floor(y)),cells_-1);
    const auto u=x-a, v=y-b;
    const std::array weights{(1.-u)*(1.-v),u*(1.-v),(1.-u)*v,u*v};
    const auto origin=b*(cells_+1)+a;
    const std::array samples{grid_[origin],grid_[origin+1],grid_[origin+cells_+1],grid_[origin+cells_+2]};
    double depth=0.,mass=0.;
    for (std::size_t i=0;i<samples.size();++i) {
        if (!std::isfinite(samples[i])) continue;
        depth+=weights[i]*samples[i];
        mass+=weights[i];
    }
    return mass>.15 ? depth/mass : fallback;
}

std::vector<double> linspace(double begin,double end,std::size_t count) {
    std::vector<double> values(count,begin);
    if (count>1) {
        const double step=(end-begin)/(count-1);
        for (std::size_t i=1;i+1<count;++i) values[i]=begin+step*i;
        values.back()=end;
    }
    return values;
}

double interpolate(double x,std::span<const double> coordinates,std::span<const double> values) {
    if (x<=coordinates.front()) return values.front();
    if (x>=coordinates.back()) return values.back();
    const auto i=std::upper_bound(coordinates.begin(),coordinates.end(),x)-coordinates.begin()-1;
    return mix(values[i],values[i+1],(x-coordinates[i])/(coordinates[i+1]-coordinates[i]));
}

double profile(double station,std::span<const XY> points) {
    if (station<=points.front()[0]) return points.front()[1];
    if (station>=points.back()[0]) return points.back()[1];
    const auto next=std::upper_bound(points.begin(),points.end(),station,
        [](double value,XY point){return value<point[0];});
    const auto [a,x]=*(next-1);
    const auto [b,y]=*next;
    return mix(x,y,(station-a)/(b-a));
}

double median(std::vector<double> values) {
    if (values.empty()) throw std::invalid_argument("Cannot measure an empty section");
    std::sort(values.begin(),values.end());
    const auto mid=values.size()/2;
    return values.size()%2 ? values[mid] : .5*(values[mid-1]+values[mid]);
}

SectionSample Sections::at(double station) const {
    const auto t=std::clamp(station,0.,1.)*(radius.size()-1);
    const auto i=static_cast<std::size_t>(t);
    const auto j=std::min(i+1,radius.size()-1);
    const auto weight=t-i;
    XY normal{mix(normals[i][0],normals[j][0],weight),mix(normals[i][1],normals[j][1],weight)};
    const auto length=std::max(std::hypot(normal[0],normal[1]),1.e-8);
    return {{mix(centers[i][0],centers[j][0],weight),mix(centers[i][1],centers[j][1],weight)},
        {normal[0]/length,normal[1]/length},mix(radius[i],radius[j],weight),mix(depth[i],depth[j],weight)};
}

SectionFit fitSections(const Mask& mask,std::span<const XY> centers,std::span<const XY> tangents,
    std::span<const double> prior,double search,double smoothing) {
    SectionFit fit;
    for (const auto t : tangents) fit.normals.push_back({t[1],-t[0]});
    const auto measured=observedSections(mask,centers,fit.normals,search);
    std::vector<double> center,radius,confidence,ratios;
    for (std::size_t i=0;i<measured.size();++i) {
        center.push_back((measured[i][0]+measured[i][1])*.5);
        radius.push_back((measured[i][1]-measured[i][0])*.5);
        const bool trusted=std::isfinite(radius.back()) && std::abs(center.back())<search*.70;
        confidence.push_back(trusted);
        if (trusted) ratios.push_back(std::clamp(radius.back()/prior[i],.48,2.2));
    }
    const auto measuredCount=ratios.size();
    const auto scale=ratios.empty()?1.:median(std::move(ratios));
    std::vector<double> fittedPrior;
    for (const auto value : prior) fittedPrior.push_back(value*scale);
    fit.width=regularize(radius,fittedPrior,confidence,smoothing);
    const auto offset=regularize(center,std::vector<double>(prior.size()),confidence,smoothing);
    double residual=0.;
    for (std::size_t i=0;i<prior.size();++i) {
        fit.width[i]=std::max(.23*prior[i],fit.width[i]);
        fit.centers.push_back({centers[i][0]+offset[i]*fit.normals[i][0],
            centers[i][1]+offset[i]*fit.normals[i][1]});
        if (confidence[i]) residual+=std::abs(offset[i]-fit.width[i]-measured[i][0])+
            std::abs(offset[i]+fit.width[i]-measured[i][1]);
    }
    fit.metrics={{"sampled_sections",prior.size()},{"measured_sections",measuredCount},
        {"mean_edge_residual_px",measuredCount?boost::json::value(std::nearbyint(residual*500./measuredCount)/1000.):nullptr}};
    return fit;
}

Surface makeLoft(std::string name,MaskPtr mask,std::string zone,Sections sections,
    std::span<const double> frontDepth,std::span<const double> backDepth,boost::json::object metrics,
    std::size_t resolution,std::size_t pleats) {
    Surface result;
    result.name=std::move(name); result.mask=std::move(mask);
    result.zone=std::move(zone); result.details=std::move(metrics);
    const auto count=sections.centers.size();
    const auto theta=linspace(0.,2.*std::numbers::pi,resolution+1);
    const auto weights=linspace(0.,1.,count);
    for (std::size_t i=0;i<count;++i) {
        for (std::size_t j=0;j<resolution;++j) {
            const auto variation=pleats?1.+.045*weights[i]*std::cos(pleats*theta[j]):1.;
            const auto x=sections.radius[i]*std::cos(theta[j])*variation;
            const auto dz=std::sin(theta[j]);
            const auto depth=dz>=0.?frontDepth[i]:backDepth[i];
            result.points.push_back({sections.centers[i][0]+sections.normals[i][0]*x,
                sections.centers[i][1]+sections.normals[i][1]*x,sections.depth[i]+depth*dz*variation});
        }
    }
    const auto r=static_cast<std::uint32_t>(resolution);
    for (std::uint32_t i=0;i+1<count;++i)
        for (std::uint32_t j=0;j<r;++j) {
            const auto a=i*r+j,b=i*r+(j+1)%r;
            result.faces.push_back({a,b,b+r});
            result.faces.push_back({a,b+r,a+r});
            result.textured.insert(result.textured.end(),2,j<r/2);
        }
    for (const auto i : {std::size_t{0},count-1}) {
        const auto cap=static_cast<std::uint32_t>(result.points.size());
        result.points.push_back({sections.centers[i][0],sections.centers[i][1],sections.depth[i]});
        const auto base=static_cast<std::uint32_t>(i)*r;
        for (std::uint32_t j=0;j<r;++j) {
            Triangle face{cap,base+j,base+(j+1)%r};
            if (i==0) std::reverse(face.begin(),face.end());
            result.faces.push_back(face);
            result.textured.push_back(j<r/2);
        }
    }
    result.sections=std::move(sections);
    return result;
}

CurveStations curveStations(std::span<const XYZ> joints,std::span<const double> stations) {
    std::vector<double> parameter{0.};
    for (std::size_t i=1;i<joints.size();++i) {
        const auto length=std::hypot(joints[i][0]-joints[i-1][0],joints[i][1]-joints[i-1][1]);
        if (length<1.e-5) throw std::invalid_argument("Body joints must be separated along the neutral plane");
        parameter.push_back(parameter.back()+length);
    }
    const auto total=parameter.back();
    for (auto& y : parameter) y/=total;
    CurveStations result;
    for (const auto station : stations) {
        const auto next=std::upper_bound(parameter.begin(),parameter.end(),station);
        const auto j=std::clamp<std::ptrdiff_t>(next-parameter.begin(),1,joints.size()-1);
        const auto t=(station-parameter[j-1])/(parameter[j]-parameter[j-1]);
        XYZ row{};
        for (std::size_t axis=0;axis<3;++axis) row[axis]=mix(joints[j-1][axis],joints[j][axis],t);
        result.values.push_back(row);
    }
    for (std::size_t i=0;i<stations.size();++i) {
        const auto a=result.values[i?i-1:0], b=result.values[std::min(i+1,stations.size()-1)];
        const auto x=b[0]-a[0], y=b[1]-a[1];
        const auto length=std::hypot(x,y);
        result.tangents.push_back({x/length,y/length});
    }
    return result;
}

Surface fitLimb(std::string name,MaskPtr mask,std::span<const XYZ> joints,const boost::json::object& spec,
    double radius,std::string zone,std::size_t count,bool endClose,bool seatedRoot) {
    const auto t=linspace(0.,1.,count);
    const auto& op=spec.at("geometry").as_object().at("operators").as_array().front().as_object();
    std::vector<XY> depthProfile;
    for (const auto& pair : op.at("depth_profile").as_array())
        depthProfile.push_back({pair.as_array()[0].to_number<double>(),pair.as_array()[1].to_number<double>()});
    const auto samples=curveStations(joints,t);
    const std::array<XY,4> close{{{0,.75},{.52,1},{.96,.9},{1,.28}}};
    const std::array<XY,4> seating{{{0,0},{.12,.18},{.30,1},{1,1}}};
    std::vector<double> chart,prior,centerDepth;
    std::vector<XY> centers;
    for (std::size_t i=0;i<count;++i) {
        chart.push_back(profile(t[i],depthProfile));
        prior.push_back(std::max(.07,chart.back())*radius*(endClose?profile(t[i],close):1.));
        centers.push_back({samples.values[i][0],samples.values[i][1]});
        centerDepth.push_back(samples.values[i][2]);
    }
    auto fit=fitSections(*mask,centers,samples.tangents,prior,radius*3.4);
    if (seatedRoot) for (std::size_t i=0;i<count;++i)
        for (std::size_t axis=0;axis<2;++axis)
            fit.centers[i][axis]=mix(centers[i][axis],fit.centers[i][axis],profile(t[i],seating));
    double coefficient=.24;
    for (const auto& tunable : spec.at("tunables").as_array())
        if (tunable.as_object().at("id")==op.at("depth"))
            coefficient=tunable.as_object().at("default").to_number<double>();
    std::vector<double> front,back;
    for (std::size_t i=0;i<count;++i) {
        front.push_back(fit.width[i]*(1.8*coefficient)*(.75+.25*chart[i]));
        back.push_back(front.back()*1.05);
    }
    return makeLoft(std::move(name),std::move(mask),std::move(zone),
        {std::move(fit.centers),std::move(fit.normals),std::move(fit.width),std::move(centerDepth)},
        front,back,std::move(fit.metrics));
}

AxialFit fitAxial(std::string name,MaskPtr mask,std::span<const double> ys,
    std::span<const double> xs,std::span<const double> radii,std::span<const double> centerDepth,
    const std::array<std::vector<XY>,2>& depthProfiles,std::string zone,
    std::span<const double> depthReference,std::size_t pleats) {
    std::vector<XY> centers;
    const std::vector<XY> tangents(ys.size(),{0.,1.});
    for (std::size_t i=0;i<ys.size();++i) centers.push_back({xs[i],ys[i]});
    auto fit=fitSections(*mask,centers,tangents,radii,*std::max_element(radii.begin(),radii.end())*1.9,5.);
    if (depthReference.empty()) depthReference=fit.width;
    AxialSection section{fit.centers,fit.width,{centerDepth.begin(),centerDepth.end()},{},{}};
    for (std::size_t i=0;i<ys.size();++i) {
        const auto t=(ys[i]-ys.front())/(ys.back()-ys.front());
        section.front.push_back(depthReference[i]*profile(t,depthProfiles[0]));
        section.rear.push_back(depthReference[i]*profile(t,depthProfiles[1]));
    }
    auto result=makeLoft(std::move(name),std::move(mask),std::move(zone),
        {std::move(fit.centers),std::move(fit.normals),std::move(fit.width),section.centerDepth},
        section.front,section.rear,std::move(fit.metrics),40,pleats);
    return {std::move(result),std::move(section)};
}

double ellipseDepth(const AxialSection& section,XY xy,bool anterior) {
    std::vector<double> x,y;
    for (const auto center : section.centers) { x.push_back(center[0]); y.push_back(center[1]); }
    const auto width=std::max(interpolate(xy[1],y,section.width),1.);
    const auto t=(xy[0]-interpolate(xy[1],y,x))/width;
    const auto radius=anterior?interpolate(xy[1],y,section.front):-interpolate(xy[1],y,section.rear);
    return interpolate(xy[1],y,section.centerDepth)+radius*std::sqrt(std::max(0.,1.-t*t));
}
}
