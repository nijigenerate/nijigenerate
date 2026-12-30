#include "layers.hpp"
#include "layer_clearance.hpp"

#include <boost/json/array.hpp>

namespace nijigenerate::autorig::fit3d::detail {
namespace {
using GridSize=std::array<std::size_t,2>;
using Bounds=std::array<XY,2>;

Bounds bounds(const Surface& surface) {
    Bounds result{{{inf,inf},{-inf,-inf}}};
    for (const auto p : surface.points) for (std::size_t axis=0;axis<2;++axis) {
        result[0][axis]=std::min(result[0][axis],p[axis]);
        result[1][axis]=std::max(result[1][axis],p[axis]);
    }
    return result;
}

bool adjacent(Bounds a,Bounds b) {
    return std::min(a[1][0],b[1][0])>std::max(a[0][0],b[0][0]) &&
        std::min(a[1][1],b[1][1])>std::max(a[0][1],b[0][1]);
}

double alphaAt(const Mask& mask,XY xy) {
    const auto x=std::floor(xy[0]-mask.box[0]),y=std::floor(xy[1]-mask.box[1]);
    if (!(x>=0. && y>=0. && x<mask.image.width && y<mask.image.height)) return 0.;
    return mask.image.rgba[4*(std::size_t(y)*mask.image.width+std::size_t(x))+3]/255.;
}

void keepEllipticalSections(std::vector<double>& correction,std::span<const double> depth,GridSize shape) {
    const auto [width,height]=shape;
    const auto stations=linspace(-1.,1.,width);
    std::vector<double> offset(height),slope(height),confidence(height),zeros(height);
    for (std::size_t y=0;y<height;++y) {
        double count=0.,xSum=0.,zSum=0.,variance=0.,covariance=0.;
        for (std::size_t x=0;x<width;++x) {
            const auto index=y*width+x;
            if (!std::isfinite(depth[index])) continue;
            ++count;
            xSum+=stations[x];
            zSum+=correction[index];
            variance+=stations[x]*stations[x];
            covariance+=stations[x]*correction[index];
        }
        if (count<2.) continue;
        confidence[y]=1.;
        slope[y]=(covariance-xSum*zSum/count)/(variance-xSum*xSum/count);
        offset[y]=(zSum-slope[y]*xSum)/count;
    }
    offset=regularize(offset,zeros,confidence,25.);
    slope=regularize(slope,zeros,confidence,25.);
    for (std::size_t y=0;y<height;++y) for (std::size_t x=0;x<width;++x)
        correction[y*width+x]=offset[y]+slope[y]*stations[x];
}

double bilinear(std::span<const double> field,GridSize shape,XY xy,XY low,double step) {
    const auto [width,height]=shape;
    const auto horizontal=std::clamp((xy[0]-low[0])/step,0.,double(width-1));
    const auto vertical=std::clamp((xy[1]-low[1])/step,0.,double(height-1));
    const auto x=std::min(std::size_t(horizontal),width-2),y=std::min(std::size_t(vertical),height-2);
    const auto u=horizontal-x,v=vertical-y;
    const auto i=y*width+x;
    return field[i]*(1.-u)*(1.-v)+field[i+1]*u*(1.-v)+field[i+width]*(1.-u)*v+field[i+width+1]*u*v;
}
}

ArtworkOrder::ArtworkOrder(const Artwork& artwork,LayerRanks native)
    : artwork_(artwork), native_(std::move(native)) {
    for (std::size_t i=0;i<artwork.layers.size();++i) paint_[artwork.layers[i].name]=-double(i);
}

std::vector<XY> ArtworkOrder::ranks(std::span<const std::string> names,std::span<const XY> xy,
    std::span<const std::string> seam) {
    std::vector<XY> result(xy.size(),{inf,inf});
    for (const auto& name : names) {
        const auto painted=paint_.find(name);
        if (painted==paint_.end()) continue;
        auto [mask,inserted]=masks_.try_emplace(name);
        if (inserted) mask->second=artwork_.mask(std::span(&name,1));
        const auto native=native_.find(name);
        for (std::size_t i=0;i<xy.size();++i) {
            if (alphaAt(*mask->second,xy[i])<.55) continue;
            result[i][1]=std::min(result[i][1],painted->second);
            if (native!=native_.end()) result[i][0]=std::min(result[i][0],native->second);
        }
    }
    if (!seam.empty()) {
        XY allowance{-inf,-inf};
        const auto apply=[&](std::size_t axis,const LayerRanks& order) {
            for (const auto& name : seam) {
                if (const auto found=order.find(name); found!=order.end())
                    allowance[axis]=std::max(allowance[axis],found->second);
            }
            if (allowance[axis]==-inf) allowance[axis]=inf;
        };
        apply(0,native_);
        apply(1,paint_);
        for (std::size_t i=0;i<xy.size();++i) {
            if (std::isfinite(xy[i][0]) && std::isfinite(xy[i][1]) && !std::isfinite(result[i][1]))
                result[i]=allowance;
        }
    }
    return result;
}

void layerGarments(std::span<Surface> panels,std::span<const Surface> supports,ArtworkOrder& order) {
    std::map<std::string,AnteriorChart,std::less<>> supportCharts;
    for (auto& panel : panels) {
        const auto box=bounds(panel);
        std::vector<const Surface*> neighbors;
        for (const auto& support : supports) {
            if (adjacent(box,bounds(support))) neighbors.push_back(&support);
        }
        if (neighbors.empty()) continue;
        const auto spacing=std::max(1.,std::max(panel.mask->image.width,panel.mask->image.height)/96.);
        const GridSize shape{std::max(std::size_t(8),std::size_t(std::ceil((box[1][0]-box[0][0])/spacing))+5),
            std::max(std::size_t(8),std::size_t(std::ceil((box[1][1]-box[0][1])/spacing))+5)};
        const XY origin{box[0][0]-spacing*2.,box[0][1]-spacing*2.};
        const auto count=shape[0]*shape[1];
        std::vector<XY> xy;
        for (std::size_t y=0;y<shape[1];++y) for (std::size_t x=0;x<shape[0];++x)
            xy.push_back({origin[0]+x*spacing,origin[1]+y*spacing});
        std::vector<std::string> seam;
        if (const auto* names=panel.details.if_contains("rear_source_layers")) {
            for (const auto& name : names->as_array()) seam.emplace_back(name.as_string());
        }
        const auto rank=order.ranks(panel.mask->names,xy,seam);
        const AnteriorChart neutral(panel.points,panel.faces);
        // Raster spacing is an XY sampling distance, not fabric thickness.
        constexpr double clearance=.5;
        std::vector<double> neutralZ,lower(count,-inf),upper(count,inf);
        for (const auto p : xy) neutralZ.push_back(neutral.sample(p,-inf));
        struct Overlap {
            std::vector<std::int8_t> order;
            std::vector<double> depth;
        };
        std::map<std::string,Overlap,std::less<>> comparisons;
        for (const auto* support : neighbors) {
            const auto [entry,inserted]=supportCharts.try_emplace(support->name,support->points,support->faces);
            const auto ordered=order.ranks(support->mask->names,xy);
            Overlap comparison{std::vector<std::int8_t>(count),std::vector<double>(count)};
            bool overlaps=false;
            for (std::size_t i=0;i<count;++i) {
                const auto z=entry->second.sample(xy[i],-inf);
                comparison.depth[i]=z;
                if (!std::isfinite(z) || !std::isfinite(neutralZ[i]) ||
                    !std::isfinite(rank[i][1]) || !std::isfinite(ordered[i][1])) continue;
                const auto axis=!(std::isfinite(rank[i][0]) && std::isfinite(ordered[i][0]) &&
                    rank[i][0]!=ordered[i][0]);
                if (rank[i][axis]<ordered[i][axis]) {
                    lower[i]=std::max(lower[i],z+clearance);
                    comparison.order[i]=1;
                    overlaps=true;
                } else if (rank[i][axis]>ordered[i][axis]) {
                    upper[i]=std::min(upper[i],z-clearance);
                    comparison.order[i]=-1;
                    overlaps=true;
                }
            }
            if (overlaps) comparisons.emplace(support->name,std::move(comparison));
        }
        if (comparisons.empty()) continue;
        for (std::size_t i=0;i<count;++i) lower[i]=std::min(lower[i],upper[i]);
        const auto* profile=panel.details.if_contains("depth_profile");
        const bool elliptical=profile && profile->as_string()=="periodic elliptical sections";
        auto required=lower,limit=upper;
        const auto original=panel.points;
        // Interpolation onto the real triangles can lose clearance. Feed only
        // the remaining penetration back to the solve, never a global margin.
        double previousError=inf;
        auto accepted=original;
        for (unsigned pass=0;pass<32;++pass) {
            auto correction=fitDepthLayer(neutralZ,required,limit,shape);
            if (elliptical) keepEllipticalSections(correction,neutralZ,shape);
            for (std::size_t i=0;i<panel.points.size();++i) {
                const auto& p=original[i];
                panel.points[i][2]=p[2]+bilinear(correction,shape,{p[0],p[1]},origin,spacing);
            }
            // A closed section can translate and tilt as a unit. Reapplying
            // incompatible point constraints would stretch the entire section.
            if (elliptical) break;
            const AnteriorChart projected(panel.points,panel.faces);
            double remaining=0.;
            for (std::size_t i=0;i<count;++i) {
                if (!std::isfinite(lower[i]) && !std::isfinite(upper[i])) continue;
                const auto result=projected.sample(xy[i],neutralZ[i]);
                const auto error=std::clamp(result,lower[i],upper[i])-result;
                if (std::abs(error)<clearance*.5) continue;
                if (error>0.) required[i]=std::min(limit[i],required[i]+error);
                else limit[i]=std::max(required[i],limit[i]+error);
                remaining+=error*error;
            }
            if (remaining>=previousError) {
                panel.points=std::move(accepted);
                break;
            }
            if (remaining==0.) break;
            previousError=remaining;
            accepted=panel.points;
        }
        const AnteriorChart fitted(panel.points,panel.faces);
        boost::json::object records;
        for (const auto& [name,comparison] : comparisons) {
            std::size_t front=0,rear=0,before=0,after=0;
            for (std::size_t i=0;i<count;++i) {
                const auto sign=comparison.order[i];
                if (!sign) continue;
                front+=sign>0;
                rear+=sign<0;
                const auto z=comparison.depth[i];
                const auto result=fitted.sample(xy[i],-inf);
                before+=sign>0 ? neutralZ[i]<=z : neutralZ[i]>=z;
                after+=sign>0 ? result<=z : result>=z;
            }
            records[name]={{"front_samples",front},{"rear_samples",rear},
                {"inverted_before",before},{"inverted_after",after}};
        }
        panel.details["artwork_layer_order"]=std::move(records);
    }
}
}
