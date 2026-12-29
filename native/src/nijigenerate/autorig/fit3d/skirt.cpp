#include "skirt.hpp"
#include <boost/json/array.hpp>
#include <numbers>
#include <stdexcept>

namespace nijigenerate::autorig::fit3d::detail {
namespace {
bool painted(const Mask& mask,std::size_t x,std::size_t y) {
    return mask.image.rgba[(y*mask.image.width+x)*4+3]>=96;
}

}

boost::json::object skirtWithSideDrapes(const Mask& front,const Mask* rear,const std::array<XYZ,2>& hips) {
    const auto center=(hips[0][0]+hips[1][0])*.5,y=(hips[0][1]+hips[1][1])*.5;
    const auto quarter=std::abs(hips[0][0]-hips[1][0])*.25;
    if (!rear || y<front.box[1] || y>=front.box[3]) return {};
    std::vector<std::size_t> columns;
    for (std::size_t x=0;x<front.image.width;++x)
        if (std::abs(double(front.box[0])+x+.5-center)<=quarter) columns.push_back(x);
    if (columns.empty()) return {};
    const auto seen=[&](std::size_t r) {
        return 2*std::count_if(columns.begin(),columns.end(),[&](auto x){return painted(front,x,r);})
            >=static_cast<std::ptrdiff_t>(columns.size());
    };
    if (!seen(static_cast<std::size_t>(y-front.box[1]))) return {};
    auto hem=front.image.height;
    while (!seen(hem-1)) --hem;
    const auto height=front.box[1]+static_cast<double>(hem);
    if (!(rear->box[1]<height && height<rear->box[3])) return {};
    std::size_t left=0,right=0,rows=0;
    for (auto r=hem;r<front.image.height;++r) {
        bool l=false,b=false;
        for (std::size_t x=0;x<columns.front();++x) l=l || painted(front,x,r);
        for (auto x=columns.back()+1;x<front.image.width;++x) b=b || painted(front,x,r);
        left+=l; right+=b; rows+=l || b;
    }
    if (rows<quarter) return {};
    return {{"front_center_hem_y_px",height},{"extending_side_rows",boost::json::array{left,right}}};
}

SkirtProfile silhouetteProfile(const Mask& mask,std::span<const double> heights,std::span<const double> prior) {
    const auto [left,top,right,bottom]=mask.box;
    const auto rows=mask.image.height,columns=mask.image.width;
    std::vector<double> levels,lo,hi,lowerLeft,lowerRight;
    for (std::size_t r=0;r<rows;++r) {
        std::size_t first=columns,last=0,count=0;
        for (std::size_t x=0;x<columns;++x) if (painted(mask,x,r)) {
            first=std::min(first,x); last=x; ++count;
        }
        if (count<std::max(4.,columns*.018)) continue;
        const auto y=top+(r+.5)*(bottom-top)/rows;
        levels.push_back(y);
        lo.push_back(left+(first+.5)*(right-left)/columns);
        hi.push_back(left+(last+.5)*(right-left)/columns);
        if (y>=top+.62*(bottom-top)) {
            lowerLeft.push_back(lo.back());
            lowerRight.push_back(hi.back());
        }
    }
    if (levels.empty() || lowerLeft.empty()) throw std::invalid_argument("The skirt must have a visible cloth outline");
    SkirtProfile result;
    result.hemRange={quantile(std::move(lowerLeft),.07),quantile(std::move(lowerRight),.93)};
    const auto center=(result.hemRange[0]+result.hemRange[1])*.5;
    const auto radius=(result.hemRange[1]-result.hemRange[0])*.5;
    const auto t=linspace(0.,1.,heights.size());
    for (std::size_t i=0;i<heights.size();++i) {
        const auto a=interpolate(heights[i],levels,lo),b=interpolate(heights[i],levels,hi);
        const auto factor=ease((t[i]-.64)/.36);
        result.center.push_back(mix((a+b)*.5,center,factor));
        result.radius.push_back(std::max(mix((b-a)*.5,radius,factor),.72*prior[i]));
    }
    result.radius.back()=std::max(result.radius.back(),radius);
    return result;
}

std::vector<double> hemHeights(const Mask& mask,std::span<const double> x,double fallback) {
    const auto [left,top,right,bottom]=mask.box;
    const auto pixels=linspace(left,right,mask.image.width);
    std::vector<double> positions,values;
    for (std::size_t i=0;i<pixels.size();++i) {
        std::size_t count=0,end=0;
        for (std::size_t y=0;y<mask.image.height;++y)
            if (painted(mask,i,y)) { end=y; ++count; }
        if (count>=4) {
            positions.push_back(pixels[i]);
            values.push_back(top+(end+.5)*(bottom-top)/mask.image.height);
        }
    }
    if (positions.empty()) return std::vector<double>(x.size(),fallback);
    std::vector<double> raw,smoothed;
    for (const auto pixel : pixels) raw.push_back(interpolate(pixel,positions,values));
    for (std::ptrdiff_t i=0;i<static_cast<std::ptrdiff_t>(raw.size());++i) {
        double local=0.;
        for (int j=-4;j<=4;++j)
            local+=raw[std::clamp<std::ptrdiff_t>(i+j,0,raw.size()-1)]/9.;
        smoothed.push_back(local);
    }
    std::vector<double> result;
    for (const auto v : x)
        result.push_back(std::max(interpolate(v,pixels,smoothed),bottom-.24*(bottom-top)));
    return result;
}

Surface clothShell(std::string name,MaskPtr mask,const Mask& hemMask,std::span<const XY> centers,
    std::span<const double> width,std::span<const double> centerDepth,std::span<const double> front,
    std::span<const double> back,XY hemRange) {
    constexpr std::uint32_t corners=64;
    const auto count=static_cast<std::uint32_t>(centers.size()),n=count*corners;
    const auto t=linspace(0.,1.,count), theta=linspace(0.,2.*std::numbers::pi,corners+1);
    std::array<double,corners> x{};
    for (std::size_t i=0;i<corners;++i) x[i]=centers.back()[0]+width.back()*std::cos(theta[i]);
    const auto hem=hemHeights(hemMask,x,centers.back()[1]);
    const auto thickness=std::max(1.,median({width.begin(),width.end()})*.015);
    Surface result;
    result.name=std::move(name);
    result.mask=std::move(mask);
    result.zone="costume";
    for (const auto inside : {0.,thickness}) for (std::size_t r=0;r<count;++r)
        for (std::size_t i=0;i<corners;++i) {
            const auto c=std::cos(theta[i]),s=std::sin(theta[i]);
            constexpr bool enableRipple=false;
            const auto ripple=enableRipple ? 1.+.038*t[r]*std::cos(12.*theta[i]) : 1.;
            result.points.push_back({centers[r][0]+(width[r]-inside)*c,
                centers[r][1]+ease((t[r]-.66)/.34)*(hem[i]-centers.back()[1]),
                centerDepth[r]+((s>=0.?front[r]:back[r])*ripple-inside)*s});
        }
    for (std::uint32_t r=0;r+1<count;++r) for (std::uint32_t j=0;j<corners;++j) {
        const auto a=r*corners+j,b=r*corners+(j+1)%corners;
        result.faces.insert(result.faces.end(),{{a,b,b+corners},{a,b+corners,a+corners},
            {b+corners+n,b+n,a+n},{a+corners+n,b+corners+n,a+n}});
        result.textured.insert(result.textured.end(),2,j<corners/2);
        result.textured.insert(result.textured.end(),2,0);
    }
    for (const auto r : {0u,count-1}) for (std::uint32_t j=0;j<corners;++j) {
        const auto a=r*corners+j,b=r*corners+(j+1)%corners;
        std::array<Triangle,2> edge{{{a,b,a+n},{b,b+n,a+n}}};
        if (r==0) for (auto& face : edge) std::reverse(face.begin(),face.end());
        result.faces.insert(result.faces.end(),edge.begin(),edge.end());
        result.textured.insert(result.textured.end(),2,0);
    }
    boost::json::array sources;
    for (const auto& source : hemMask.names) sources.emplace_back(source);
    result.details={{"attachment","waist clearance; projected lateral hem and open cloth shell"},
        {"circumferential_skirt",true},
        {"hem_source_layers",std::move(sources)},{"hem_source_width_px",hemRange[1]-hemRange[0]},
        {"hem_width_px",2.*width.back()},{"hem_depth_px",front.back()+back.back()},
        {"waist_width_px",2.*width[0]}};
    return result;
}
}
