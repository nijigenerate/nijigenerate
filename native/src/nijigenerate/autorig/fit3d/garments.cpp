#include "garments.hpp"
#include "../deterministic/detail/sha256.hpp"

#include <boost/json/array.hpp>
#include <numeric>
#include <stdexcept>

namespace nijigenerate::autorig::fit3d::detail {
namespace {
constexpr std::uint32_t panelStride=GarmentAcross;
constexpr std::uint32_t panelBlock=GarmentRows*GarmentAcross;

template<class Emit>
void panelFaces(Emit emit) {
    for (std::uint32_t y=0;y+1<GarmentRows;++y) for (std::uint32_t x=0;x+1<GarmentAcross;++x) {
        const auto k=y*panelStride+x;
        emit(Triangle{k,k+panelStride+1,k+1},true);
        emit(Triangle{k,k+panelStride,k+panelStride+1},true);
        emit(Triangle{k+1+panelBlock,k+panelStride+1+panelBlock,k+panelBlock},false);
        emit(Triangle{k+panelStride+1+panelBlock,k+panelStride+panelBlock,k+panelBlock},false);
    }
    std::vector<std::uint32_t> rim;
    for (std::uint32_t x=0;x<panelStride;++x) rim.push_back(x);
    for (std::uint32_t y=1;y<GarmentRows;++y) rim.push_back(y*panelStride+panelStride-1);
    for (auto x=panelStride-1;x-- > 0;) rim.push_back((GarmentRows-1)*panelStride+x);
    for (std::uint32_t y=GarmentRows-1;--y>0;) rim.push_back(y*panelStride);
    for (std::size_t i=0;i<rim.size();++i) {
        const auto a=rim[i],b=rim[(i+1)%rim.size()];
        emit(Triangle{a,b,b+panelBlock},false);
        emit(Triangle{a,b+panelBlock,a+panelBlock},false);
    }
}
}

const std::string& panelTopologyId() {
    static const auto id=[] {
        deterministic::contracts::detail::Sha256 digest;
        panelFaces([&](Triangle triangle,bool) {
            std::array<std::uint8_t,12> bytes;
            for (std::size_t i=0;i<triangle.size();++i) for (unsigned j=0;j<4;++j)
                bytes[4*i+j]=static_cast<std::uint8_t>(triangle[i]>>(8*j));
            digest.put(bytes);
        });
        constexpr std::string_view digits="0123456789abcdef";
        std::string hex;
        for (const auto value : digest.finish()) { hex+=digits[value>>4]; hex+=digits[value&15]; }
        return hex;
    }();
    return id;
}

GarmentOutline outline(const Mask& mask,bool mirror) {
    const auto width=mask.image.width, height=mask.image.height;
    const auto minimum=std::max(3.,std::nearbyint(width*.013));
    std::vector<double> valid,left,right,fill;
    for (std::size_t y=0;y<height;++y) {
        std::size_t first=width,last=0,count=0;
        for (std::size_t x=0;x<width;++x) {
            if (mask.image.rgba[4*(y*width+x)+3]<96) continue;
            first=std::min(first,x);
            last=x+1;
            ++count;
        }
        if (count<static_cast<std::size_t>(minimum)) continue;
        valid.push_back((y+.5)/height);
        left.push_back(double(first)/width);
        right.push_back(double(last)/width);
        fill.push_back(double(count)/(last-first));
    }
    if (valid.empty()) throw std::invalid_argument("No garment outline");
    GarmentOutline result;
    const auto levels=linspace(0.,1.,GarmentRows);
    for (std::size_t i=0;i<levels.size();++i) {
        const auto t=levels[i];
        const auto lo=interpolate(t,valid,left), hi=interpolate(t,valid,right);
        result.left[i]=mirror ? 1.-hi : lo;
        result.right[i]=mirror ? 1.-lo : hi;
        if (t>=valid.front() && t<=valid.back()) result.confidence[i]=interpolate(t,valid,fill);
    }
    return result;
}

std::pair<std::string,boost::json::object> skirtKind(const Mask& mask) {
    const auto edge=outline(mask);
    std::vector<double> upper,lower;
    double peak=0.;
    const auto levels=linspace(0.,1.,GarmentRows);
    for (std::size_t i=0;i<levels.size();++i) {
        const auto span=(edge.right[i]-edge.left[i])*edge.confidence[i];
        peak=std::max(peak,span);
        if (levels[i]>=1./8. && levels[i]<=3./8.) upper.push_back(edge.confidence[i]);
        if (levels[i]>=5./8. && levels[i]<=7./8.) lower.push_back(span);
    }
    const auto continuity=median(std::move(upper));
    const auto lowerSpan=std::accumulate(lower.begin(),lower.end(),0.)/(lower.size()*peak);
    return {std::hypot(1.-continuity,1.-lowerSpan)>.5 ? "drape" : "skirt",
        {{"upper_outline_continuity",continuity},{"lower_relative_span",lowerSpan}}};
}

std::array<GarmentStations,2> GarmentBase::adaptedEdges(const Mask& mask,bool mirror) const {
    const auto measured=outline(mask,mirror);
    double weightSum=0.,weightedShift=0.;
    for (std::size_t i=0;i<GarmentRows;++i) {
        weightSum+=measured.confidence[i];
        weightedShift+=(measured.left[i]+measured.right[i]-left[i]-right[i])*.5*measured.confidence[i];
    }
    const auto shift=weightedShift/std::max(weightSum,1.);
    GarmentStations residualLeft{},residualRight{},zeros{};
    for (std::size_t i=0;i<GarmentRows;++i) {
        residualLeft[i]=measured.left[i]-left[i]-shift;
        residualRight[i]=measured.right[i]-right[i]-shift;
    }
    const auto fittedLeft=regularize(residualLeft,zeros,measured.confidence,1.,1./GarmentRows);
    const auto fittedRight=regularize(residualRight,zeros,measured.confidence,1.,1./GarmentRows);
    const auto border=1./mask.image.width;
    std::array<GarmentStations,2> edges;
    for (std::size_t i=0;i<GarmentRows;++i) {
        auto lo=left[i]+shift+fittedLeft[i], hi=right[i]+shift+fittedRight[i];
        for (auto j=i ? i-1 : i;j<=std::min(i+1,GarmentRows-1);++j) {
            lo=std::min(lo,measured.left[j]);
            hi=std::max(hi,measured.right[j]);
        }
        lo-=border;
        hi+=border;
        edges[0][i]=mirror ? 1.-hi : lo;
        edges[1][i]=mirror ? 1.-lo : hi;
    }
    return edges;
}

std::vector<double> GarmentBase::skirtRadius(std::span<const double> stations,double sourceWidth) const {
    const auto levels=linspace(0.,1.,GarmentRows);
    GarmentStations radius;
    for (std::size_t i=0;i<GarmentRows;++i) radius[i]=(right[i]-left[i])*.5;
    std::vector<double> fitted;
    for (const auto t : stations) fitted.push_back(interpolate(t,levels,radius)*sourceWidth);
    return fitted;
}

Surface GarmentBase::panel(std::string name,MaskPtr mask,const SectionDepth& mount,
    std::span<const std::string> anchors,bool mirror,std::string zone,bool rear) const {
    const auto [lo,hi]=adaptedEdges(*mask,mirror);
    const auto height=linspace(0.,1.,GarmentRows), across=linspace(0.,1.,GarmentAcross);
    constexpr auto block=panelBlock;
    std::vector<XY> xy;
    xy.reserve(block);
    for (std::size_t y=0;y<GarmentRows;++y) {
        for (const auto u : across) {
            xy.push_back({mask->box[0]+mix(lo[y],hi[y],u)*mask->image.width,
                mask->box[1]+height[y]*mask->image.height});
        }
    }
    const auto depth=mount(xy,{});
    Surface result;
    result.name=std::move(name);
    result.zone=std::move(zone);
    result.mask=std::move(mask);
    result.cutout=true;
    const auto seam=std::max(1.,std::min(double(result.mask->image.width)/GarmentAcross,
                                       double(result.mask->image.height)/GarmentRows));
    result.points.reserve(2*block);
    for (std::size_t side=0;side<2;++side) {
        for (std::size_t i=0;i<block;++i) {
            const auto z=depth[1].empty() ? depth[0][i]+(side ? 0. : seam) : depth[side][i];
            result.points.push_back({xy[i][0],xy[i][1],z});
        }
    }
    panelFaces([&](Triangle triangle,bool front) {
        result.faces.push_back(triangle);
        result.textured.push_back(front!=rear);
    });
    boost::json::array attachment;
    for (const auto& anchor : anchors) attachment.emplace_back(anchor);
    result.details={{"garment_base",group},{"canonical_samples",examples.size()},
        {"shared_topology_sha256",panelTopologyId()},
        {"attachment",std::move(attachment)}};
    return result;
}

GarmentBase inferGarment(std::string group,std::span<const GarmentExample> observations) {
    if (observations.empty()) throw std::invalid_argument("No teaching examples for garment base");
    GarmentBase base;
    base.group=std::move(group);
    std::vector<GarmentOutline> charts;
    for (const auto& observation : observations) {
        charts.push_back(outline(*observation.mask,observation.mirror));
        base.examples.push_back(observation.name);
    }
    for (std::size_t i=0;i<GarmentRows;++i) {
        std::vector<double> left,right;
        for (const auto& chart : charts) {
            left.push_back(chart.left[i]);
            right.push_back(chart.right[i]);
        }
        base.left[i]=median(std::move(left));
        base.right[i]=median(std::move(right));
    }
    return base;
}
}
