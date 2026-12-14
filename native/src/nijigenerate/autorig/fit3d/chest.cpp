#include "chest.hpp"

#include "artwork.hpp"
#include <boost/json/array.hpp>

namespace nijigenerate::autorig::fit3d::detail {
namespace {
std::vector<double> wall(const AnteriorChart& chart,std::span<const XYZ> points,double fallback) {
    XY mean{};
    for (const auto p : points) {
        mean[0]+=p[0]/points.size();
        mean[1]+=p[1]/points.size();
    }
    std::array<std::array<double,4>,3> matrix{};
    std::size_t count=0;
    for (const auto p : points) {
        const auto depth=chart.sample({p[0],p[1]},-inf);
        if (!std::isfinite(depth)) continue;
        ++count;
        const std::array basis{1.,p[0]-mean[0],p[1]-mean[1],depth};
        for (std::size_t row=0;row<3;++row)
            for (std::size_t col=0;col<4;++col) matrix[row][col]+=basis[row]*basis[col];
    }
    if (count<3) return std::vector<double>(points.size(),fallback);
    for (std::size_t column=0;column<3;++column) {
        auto pivot=column;
        for (auto row=column+1;row<3;++row)
            if (std::abs(matrix[row][column])>std::abs(matrix[pivot][column])) pivot=row;
        std::swap(matrix[column],matrix[pivot]);
        const auto divisor=matrix[column][column];
        if (std::abs(divisor)<1.e-12) return std::vector<double>(points.size(),fallback);
        for (auto& value : matrix[column]) value/=divisor;
        for (std::size_t row=0;row<3;++row) if (row!=column) {
            const auto scale=matrix[row][column];
            for (std::size_t i=0;i<4;++i) matrix[row][i]-=scale*matrix[column][i];
        }
    }
    std::vector<double> result;
    for (const auto p : points)
        result.push_back(matrix[0][3]+matrix[1][3]*(p[0]-mean[0])+matrix[2][3]*(p[1]-mean[1]));
    return result;
}

XY limits(std::span<const XYZ> points,std::size_t axis) {
    const auto [a,b]=std::minmax_element(points.begin(),points.end(),[=](XYZ l,XYZ r){return l[axis]<r[axis];});
    return {(*a)[axis],(*b)[axis]};
}

std::vector<double> depths(std::span<const XYZ> points) {
    std::vector<double> result;
    for (const auto p : points) result.push_back(p[2]);
    return result;
}

double crestY(std::span<const XYZ> points,std::span<const double> z,
    std::span<const XYZ> coordinates,std::size_t axis) {
    const auto threshold=quantile({z.begin(),z.end()},.95);
    std::vector<double> peak;
    for (std::size_t i=0;i<points.size();++i) if (z[i]>=threshold) peak.push_back(coordinates[i][axis]);
    return median(std::move(peak));
}

boost::json::array names(const Mask& mask) {
    boost::json::array result;
    for (const auto& name : mask.names) result.emplace_back(name);
    return result;
}

bool separateLobes(const Mask& mask,double middle) {
    if (middle<=mask.box[0] || middle>=mask.box[2]) return false;
    std::array<bool,2> present{};
    for (int y=mask.box[1]; y<mask.box[3]; ++y) {
        if (mask.contains({middle,y+.5})) return false;
        for (int x=mask.box[0]; x<mask.box[2]; ++x) {
            const auto side=x+.5>middle;
            present[side] |= mask.contains({x+.5,y+.5});
        }
    }
    return present[0] && present[1];
}
}

std::array<Surface,2> fitChest(const Template& model,const M40TemplateFit& fitter,
    const TrunkRegistration& trunk,const Surface& torso,const Surface& guide,MaskPtr painted,
    MaskPtr anatomy,const std::array<MaskPtr,2>& halves,const std::array<MaskPtr,2>& highlights,MaskPtr skin,
    double middle, bool explicitChest) {
    if (!painted) painted=anatomy?anatomy:guide.mask;
    const auto& body=model.parts.at("Torso");
    const auto stockSurface=fitter.makeSurface("Torso","Torso",body.vertices,guide);
    const AnteriorChart stockWall(body.vertices,stockSurface.faces),mountWall(torso.points,torso.faces);
    const std::array labels{"Breasts.L","Breasts.R"};
    const auto chestY=(model.parts.at(labels[0]).pivot[1]+model.parts.at(labels[1]).pivot[1])*.5;
    const auto localScale=trunk.scalesAt(chestY)[0];
    std::vector<XYZ> envelope;
    for (const auto* label : labels) {
        const auto& vertices=model.parts.at(label).vertices;
        envelope.insert(envelope.end(),vertices.begin(),vertices.end());
    }
    const auto [left,right]=limits(envelope,0);
    const auto [top,bottom]=limits(envelope,1);
    const auto scale=std::min({localScale,(painted->box[2]-painted->box[0])/(right-left),
        (painted->box[3]-painted->box[1])/(bottom-top)});
    const auto centerY=std::min(std::max(alphaCenter(*painted)[1],painted->box[1]+scale*(chestY-top)),
        painted->box[3]-scale*(bottom-chestY));
    const auto paired=halves[0] && halves[1];
    const bool drawsAnatomy=paired || (explicitChest &&
        ((anatomy && anatomy->names==painted->names) || separateLobes(*painted,middle)));
    const auto bodyDepth=median(depths(body.vertices));
    std::array<Surface,2> output;
    for (std::size_t side=0;side<2;++side) {
        const auto& stock=model.parts.at(labels[side]).vertices;
        std::vector<XYZ> points=stock,warped;
        for (const auto p : stock) warped.push_back(trunk.warp(p));
        const auto fallback=median(depths(warped));
        const auto originalWall=wall(stockWall,stock,bodyDepth);
        const auto reference=paired?halves[side]:painted;
        MaskPtr mask;
        auto depthScale=scale;
        auto fittedY=centerY;
        const auto [first,last]=limits(stock,1);
        if (paired) {
            const auto [x0,x1]=limits(stock,0);
            const XY scales{(reference->box[2]-reference->box[0])/(x1-x0),
                (reference->box[3]-reference->box[1])/(last-first)};
            for (auto& p : points) {
                p[0]=reference->box[0]+(p[0]-x0)*scales[0];
                p[1]=reference->box[1]+(p[1]-first)*scales[1];
            }
            depthScale=std::min(localScale,std::sqrt(scales[0]*scales[1]));
            fittedY=(reference->box[1]+reference->box[3])*.5;
            mask=reference;
        } else {
            for (auto& p : points) {
                p[0]=p[0]*scale+middle;
                p[1]=(p[1]-chestY)*scale+centerY;
            }
            if (anatomy) {
                auto box=anatomy->box;
                if (side==0) box[0]=std::max(box[0],static_cast<int>(std::nearbyint(middle)));
                else box[2]=std::min(box[2],static_cast<int>(std::nearbyint(middle)));
                if (box[2]>box[0]) mask=crop(*anatomy,box);
            }
        }
        const auto mount=[&](std::span<const XYZ> xy) {
            auto z=wall(mountWall,xy,fallback);
            for (std::size_t i=0;i<z.size();++i) z[i]+=(stock[i][2]-originalWall[i])*depthScale;
            return z;
        };
        auto depth=mount(points);
        boost::json::object details;
        if (const auto& highlight=highlights[side]; paired && highlight) {
            const auto anchor=alphaCenter(*highlight);
            const auto low=reference->box[1],high=reference->box[3];
            if (low<anchor[1] && anchor[1]<high && reference->contains(anchor)) {
                auto peak=crestY(points,depth,stock,1);
                auto trial=points;
                auto best=inf;
                for (std::size_t i=0;i<4 && first<peak && peak<last;++i) {
                    const SmoothMap fit({first,peak,last},{double(low),anchor[1],double(high)});
                    for (std::size_t j=0;j<trial.size();++j) trial[j][1]=fit(stock[j][1]);
                    auto mounted=mount(trial);
                    const auto error=std::abs(crestY(trial,mounted,trial,1)-anchor[1]);
                    const auto next=crestY(trial,mounted,stock,1);
                    if (error<best) {
                        points=trial;
                        depth=std::move(mounted);
                        best=error;
                        details["chest_height_source_layers"]=names(*highlight);
                        details["chest_height_reference_y_px"]=anchor[1];
                    }
                    if (next==peak) break;
                    peak=next;
                }
            }
        }
        for (std::size_t i=0;i<points.size();++i) points[i][2]=depth[i];
        const auto x=limits(points,0),y=limits(points,1),trunkY=limits(warped,1);
        details["chest_layers"]=names(*reference);
        if (drawsAnatomy) details["painted_chest_layers"]=names(*reference);
        details["chest_center_y_px"]=fittedY;
        details["chest_crest_y_px"]=crestY(points,depth,points,1);
        details["chest_width_px"]=x[1]-x[0];
        details["chest_height_px"]=y[1]-y[0];
        details["height_with_trunk_warp_px"]=trunkY[1]-trunkY[0];
        auto fittedGuide=guide;
        fittedGuide.mask=mask?mask:skin;
        if (!mask) fittedGuide.solidRgb=dominantColor(skin->image);
        output[side]=fitter.makeSurface(labels[side],labels[side],std::move(points),fittedGuide,details);
    }
    return output;
}
}
