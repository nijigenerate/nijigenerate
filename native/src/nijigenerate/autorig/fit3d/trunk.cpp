#include "trunk.hpp"
#include <boost/json/array.hpp>
#include <numbers>
#include <numeric>
#include <stdexcept>

namespace nijigenerate::autorig::fit3d::detail {
namespace {
XY yRange(const Part& part) {
    XY result{inf,-inf};
    for (const auto p : part.vertices) {
        result[0]=std::min(result[0],p[1]); result[1]=std::max(result[1],p[1]);
    }
    return result;
}

struct StockSlice {
    explicit StockSlice(const Part& part) : points(part.vertices) {
        for (const auto& primitive : part.primitives)
            faces.insert(faces.end(),primitive.triangles.begin(),primitive.triangles.end());
    }
    MeshView view() const { return {points,faces}; }
    std::span<const XYZ> points;
    std::vector<Triangle> faces;
};

XYZ midpoint(XYZ a,XYZ b) {
    return {(a[0]+b[0])*.5,(a[1]+b[1])*.5,(a[2]+b[2])*.5};
}

boost::json::array layers(const Mask& mask) {
    boost::json::array names;
    for (const auto& name : mask.names) names.emplace_back(name);
    return names;
}
}

TrunkRegistration::TrunkRegistration(const Template& stock,const Joints& j,const TrunkArtwork& art)
    : knees_(artworkKnees(stock,j,art.legs)) {
    const auto& torso=stock.parts.at("Torso");
    const auto& lowerHip=stock.parts.at("Lower Hip");
    const auto& leftArm=stock.parts.at("Upper Arm.L");
    const auto& rightArm=stock.parts.at("Upper Arm.R");
    const auto& leftThigh=stock.parts.at("Upper Leg.L");
    const auto& rightThigh=stock.parts.at("Upper Leg.R");
    const auto neckStock=stock.parts.at("Neck").pivot[1];
    const auto shoulderStock=midpoint(leftArm.pivot,rightArm.pivot)[1];
    const auto hipTop=yRange(lowerHip)[0], crotchStock=yRange(lowerHip)[1];
    const auto thighStock=midpoint(leftThigh.pivot,rightThigh.pivot)[1];
    const auto kneeStock=midpoint(stock.parts.at("Lower Leg.L").pivot,stock.parts.at("Lower Leg.R").pivot)[1];
    const auto ankleStock=midpoint(stock.parts.at("Foot.L").pivot,stock.parts.at("Foot.R").pivot)[1];
    const auto chestStart=yRange(stock.parts.at("Breasts.L"))[1];
    auto shoulder=midpoint(j.at("UpperArm.L"),j.at("UpperArm.R"));
    const auto thighBone=midpoint(j.at("Thigh.L"),j.at("Thigh.R"));
    const auto knee=midpoint(knees_[0].point,knees_[1].point)[1];
    const auto ankle=midpoint(j.at("Foot.L"),j.at("Foot.R"))[1];
    const auto pelvisX=j.at("Pelvis")[0];
    const auto spine=j.at("Spine");
    // In a turned pose one projected upper arm can lie well beyond the
    // rib cage. The neck-to-spine line is independent of that arm.
    const auto cervical=j.at("Neck");
    auto shoulderSpan=std::abs(j.at("UpperArm.L")[0]-j.at("UpperArm.R")[0]);
    if (cervical[1]<shoulder[1] && shoulder[1]<spine[1]) {
        const auto axis=mix(cervical[0],spine[0],(shoulder[1]-cervical[1])/(spine[1]-cervical[1]));
        const auto offset=std::abs(shoulder[0]-axis);
        if (offset>shoulderSpan/6. && offset<shoulderSpan*.5) {
            const auto nearSide=shoulderSpan*.5-offset,farSide=shoulderSpan*.5+offset;
            shoulderSpan=2.*std::sqrt(nearSide*farSide);
            shoulder[0]=axis;
        }
    }

    const StockSlice torsoMesh(torso),hipMesh(lowerHip),leftLegMesh(leftThigh),rightLegMesh(rightThigh);
    const auto torsoProfile=M40Slices(std::array{torsoMesh.view()});
    double waistStock=inf, minimum=inf;
    for (const auto y : torsoProfile.rows()) if (y>=chestStart && y<=hipTop) {
        const auto width=torsoProfile.at(y)[1];
        if (width<minimum) { minimum=width; waistStock=y; }
    }
    if (!std::isfinite(waistStock)) throw std::invalid_argument("No waist interval in M40");
    auto neck=j.at("Neck")[1];
    const auto span=(knee-shoulder[1])*(shoulderStock-neckStock)/(kneeStock-shoulderStock);
    if (neck>=shoulder[1]) {
        neck=shoulder[1]-span;
        if (art.skin && neck<art.skin->box[3] && art.skin->box[3]<shoulder[1]) neck=art.skin->box[3];
    }
    if (art.skin && span>0. && shoulder[1]-neck<span) {
        const auto fraction=(leftArm.pivot[1]-yRange(leftArm)[0]+rightArm.pivot[1]-yRange(rightArm)[0])*.5/
            (shoulderStock-neckStock);
        const auto low=std::max(double(art.skin->box[3]),shoulder[1]-fraction*span);
        const auto width=std::abs(j.at("UpperArm.L")[0]-j.at("UpperArm.R")[0]);
        boost::json::array observed,names;
        if (low<shoulder[1]) for (std::size_t side=0;side<2;++side) {
            const auto& [anatomy,sleeve]=art.shoulders[side];
            const auto cap=anatomy && anatomy->box[1]<shoulder[1]?anatomy:sleeve;
            if (!cap) break;
            const auto center=j.at(side?"UpperArm.R":"UpperArm.L")[0];
            const auto columns=linspace(center-width*.045,center+width*.045,9);
            const auto heights=linspace(low,shoulder[1],32);
            std::size_t consecutive=0;
            for (std::size_t i=0;i<heights.size();++i) {
                const auto covered=std::count_if(columns.begin(),columns.end(),[&](double x) {
                    return cap->contains({x,heights[i]});
                });
                consecutive=covered>=7?consecutive+1:0;
                if (consecutive==3) {
                    observed.emplace_back(heights[i-2]);
                    for (const auto& name : cap->names) names.emplace_back(name);
                    break;
                }
            }
        }
        if (observed.size()==2) {
            const auto y=(observed[0].as_double()+observed[1].as_double())*.5;
            const auto registered=std::max(double(art.skin->box[3]),shoulder[1]-(shoulder[1]-y)/fraction);
            if (registered<neck) {
                neck=registered;
                details_["shoulder_cap_registration"]=boost::json::object{{"source_layers",std::move(names)},
                    {"observed_cap_y_px",std::move(observed)},{"neck_to_shoulder_span_px",shoulder[1]-neck}};
            }
        }
    }

    const auto capLeft=yRange(stock.parts.at("Knee Plate.L"));
    const auto capRight=yRange(stock.parts.at("Knee Plate.R"));
    const auto uncertainty=(capLeft[1]-capLeft[0]+capRight[1]-capRight[0])*.25;
    const auto minFemur=(kneeStock-thighStock-(crotchStock-thighStock)-uncertainty)/(ankleStock-kneeStock);
    const auto lowestThigh=knee-minFemur*(ankle-knee);
    const auto stockLength=crotchStock-waistStock;
    auto crotchDrawing=paintedCrotch(art.pelvis.get(),{art.legs[0].mask,art.legs[1].mask},pelvisX);
    if (crotchDrawing && !((*crotchDrawing)[1]>shoulder[1] && (*crotchDrawing)[1]<knee)) crotchDrawing.reset();
    auto waistDrawing=art.waistband?std::optional<double>{}:paintedWaist(art.torso.get(),j.at("Chest"),spine);
    double waist,top,thigh,crotch;
    std::string source;
    if (crotchDrawing) {
        crotch=(*crotchDrawing)[1];
        const auto inferred=shoulder[1]+(crotch-shoulder[1])*(waistStock-shoulderStock)/(crotchStock-shoulderStock);
        waist=waistDrawing && shoulder[1]<*waistDrawing && *waistDrawing<crotch ? *waistDrawing : inferred;
        source="painted crotch and M40 waist-to-pelvis proportions";
    } else if (waistDrawing) {
        waist=*waistDrawing;
        const auto torsoScale=(waist-shoulder[1])/(waistStock-shoulderStock);
        crotch=std::min(std::max(waist+stockLength*torsoScale,waist+1.),knee-1.);
        const auto longest=(lowestThigh-waist)/((thighStock-waistStock)/stockLength);
        if (longest<=0.) throw std::invalid_argument("Painted waist is below the allowable hip joint");
        crotch=std::min(crotch,waist+longest);
        source="painted torso waist and M40 waist-to-pelvis proportions";
    } else {
        const auto torsoScale=(knee-shoulder[1])/(kneeStock-shoulderStock);
        const auto legScale=(ankle-knee)/(ankleStock-kneeStock);
        const auto proportion=knee-(kneeStock-thighStock)*legScale;
        const auto pelvicSpan=(thighStock-hipTop)*torsoScale;
        const auto crotchSpan=(crotchStock-thighStock)*torsoScale;
        auto low=shoulder[1]+pelvicSpan;
        if (art.legs[0].mask && art.legs[1].mask) {
            const auto paintedStart=(art.legs[0].mask->box[1]+art.legs[1].mask->box[1])*.5;
            const auto seating=(thighStock-(yRange(leftThigh)[0]+yRange(rightThigh)[0])*.5)*torsoScale;
            if (std::abs(paintedStart-thighBone[1])<=seating)
                low=std::max(low,(thighBone[1]+paintedStart+seating)*.5);
        }
        if (art.waistband) low=std::max(low,art.waistband->box[3]+pelvicSpan+1.);
        const auto high=std::min(knee-crotchSpan-1.,lowestThigh);
        thigh=std::clamp((thighBone[1]+proportion)*.5,std::min(low,high),high);
        top=thigh-pelvicSpan;
        crotch=thigh+crotchSpan;
        const auto expected=shoulder[1]+(top-shoulder[1])*(waistStock-shoulderStock)/(hipTop-shoulderStock);
        const auto observed=art.waistband?(art.waistband->box[1]+art.waistband->box[3])*.5:(spine[1]+expected)*.5;
        waist=std::min(std::max(observed,shoulder[1]+1.),top-1.);
        source="M40 pelvis and femur/shin proportions with INX joint anchors";
    }
    if (crotchDrawing || waistDrawing) {
        const auto interval=(crotch-waist)/stockLength;
        top=waist+(hipTop-waistStock)*interval;
        thigh=waist+(thighStock-waistStock)*interval;
    }
    if (crotchDrawing) {
        const auto scale=(knee-shoulder[1])/(kneeStock-shoulderStock);
        std::vector<double> roots;
        for (std::size_t side=0;side<2;++side) if (const auto& mask=art.legs[side].mask) {
            const auto& part=side?rightThigh:leftThigh;
            const auto joint=j.at(side?"Thigh.R":"Thigh.L")[1];
            const auto cap=(part.pivot[1]-yRange(part)[0])*scale;
            const auto estimated=mask->box[1]+cap;
            if (waist<mask->box[1] && mask->box[1]<joint && joint<crotch && std::abs(estimated-joint)<=cap)
                roots.push_back((joint+estimated)*.5);
        }
        if (roots.size()==2) {
            const auto observed=(roots[0]+roots[1])*.5;
            const auto upper=observed-(thighStock-hipTop)*scale;
            if (waist<upper && upper<observed && observed<std::min(crotch,lowestThigh)) {
                top=upper;
                thigh=observed;
                source="painted crotch and paired thigh roots";
            }
        }
    }
    if (!(neck<shoulder[1] && shoulder[1]<waist && waist<top && top<thigh && thigh<crotch && crotch<knee)) {
        if (!(neck<shoulder[1] && shoulder[1]<knee))
            throw std::invalid_argument("The rig neck, shoulder and knee must be vertically ordered");
        crotchDrawing.reset();
        waistDrawing.reset();
        const auto reserve=[&](double y){return mix(shoulder[1],knee,(y-shoulderStock)/(kneeStock-shoulderStock));};
        waist=reserve(waistStock); top=reserve(hipTop); thigh=reserve(thighStock); crotch=reserve(crotchStock);
        source="M40 proportions between the observed shoulder and knee";
    }
    sourceRows_={neckStock,shoulderStock,waistStock,hipTop,thighStock,crotchStock,kneeStock};
    paintedCrotch_=crotchDrawing.has_value();
    height_.emplace(sourceRows_,std::vector<double>{neck,shoulder[1],waist,top,thigh,crotch,knee});
    axis_={j.at("Neck")[0],shoulder[0],spine[0],pelvisX,thighBone[0],
        crotchDrawing?(*crotchDrawing)[0]:pelvisX,pelvisX};
    pelvisDetails_={{"source",source},{"waist_y_px",waist},{"hip_top_y_px",top},
        {"thigh_axis_y_px",thigh},{"crotch_y_px",crotch},{"femur_to_shin_ratio",(knee-thigh)/(ankle-knee)},
        {"minimum_inferred_femur_to_shin_ratio",minFemur}};
    if (waistDrawing && art.torso) pelvisDetails_["waist_source_layers"]=layers(*art.torso);
    if (art.waistband) {
        pelvisDetails_["waistband_lower_edge_px"]=art.waistband->box[3];
        pelvisDetails_["waistband_source_layers"]=layers(*art.waistband);
    }

    const auto baseMeshes=std::array{torsoMesh.view(),hipMesh.view()};
    const auto overlap=yRange(torso)[1]-hipTop;
    if (overlap>0.) {
        const auto low=hipTop-overlap,high=yRange(torso)[1]+overlap;
        const std::vector knots{low-overlap,low,high,high+overlap};
        joinRows_=linspace(low,high,61);
        auto sample=joinRows_;
        sample.insert(sample.begin(),knots.front());
        sample.push_back(knots.back());
        const M40Slices section(baseMeshes,sample);
        const auto values=[&](double y) {
            const auto x=section.at(y);
            const auto z=section.depthBounds(y);
            return std::array{x[0],x[1],z[0],z[1]};
        };
        for (std::size_t axis=0;axis<4;++axis) {
            std::vector<double> coordinates;
            for (const auto y : knots) coordinates.push_back(values(y)[axis]);
            const SmoothMap curve(knots,std::move(coordinates));
            for (const auto y : joinRows_) {
                const auto before=values(y)[axis];
                const auto weight=std::pow(std::sin(std::numbers::pi*(y-low)/(high-low)),2.);
                joinBefore_[axis].push_back(before);
                joinAfter_[axis].push_back(mix(before,curve(y),weight));
            }
        }
    }

    scale_=shoulderSpan/(leftArm.pivot[0]-rightArm.pivot[0]);
    shoulderScale_=scale_;
    if (art.shoulders[0][0] && art.shoulders[1][0]) {
        const auto cap=shoulderStock-std::max(yRange(leftArm)[0],yRange(rightArm)[0]);
        const auto source=linspace(shoulderStock-.5*cap,shoulderStock+.5*cap,13);
        std::vector<double> target;
        for (const auto y : source) target.push_back(height(y));
        const StockSlice leftMesh(leftArm),rightMesh(rightArm);
        const M40Slices a(std::array{leftMesh.view()},source),b(std::array{rightMesh.view()},source);
        std::array<std::vector<double>,2> extremes;
        for (std::size_t side=0;side<2;++side) {
            const auto& [mask,sleeve]=art.shoulders[side];
            const auto sign=side?-1.:1.;
            const auto outline=paintedUnionExtents(std::array{mask.get()},target);
            std::vector<double> slack;
            if (sleeve) {
                const auto elbow=std::max({j.at(side?"Forearm.R":"Forearm.L")[1],
                    double(mask->box[1]),double(sleeve->box[1])});
                const auto wrist=std::min({j.at(side?"Hand.R":"Hand.L")[1],
                    double(mask->box[3]),double(sleeve->box[3])});
                if (wrist>elbow) {
                    auto stations=linspace(elbow,wrist,33);
                    stations.pop_back();
                    const auto inner=paintedUnionExtents(std::array{mask.get()},stations);
                    const auto outer=paintedUnionExtents(std::array{sleeve.get()},stations);
                    for (std::size_t i=0;i<stations.size();++i)
                        if (inner[i][1]>inner[i][0] && outer[i][1]>outer[i][0] &&
                            inner[i][0]>=outer[i][0] && inner[i][1]<=outer[i][1])
                            slack.push_back(side?inner[i][0]-outer[i][0]:outer[i][1]-inner[i][1]);
                }
            }
            const auto covered=paintedUnionExtents(std::array{sleeve.get()},target);
            const auto easeWidth=slack.size()>=3?median(slack):0.;
            for (std::size_t i=0;i<target.size();++i) {
                const auto [l,r]=outline[i];
                auto edge=side?l:r-1.;
                const auto valid=r>l && (!sleeve || !sleeve->contains({edge,target[i]}));
                if (!valid) {
                    const auto [lo,hi]=covered[i];
                    edge=slack.size()>=3 && hi>lo?(side?lo:hi-1.)-sign*easeWidth:inf;
                }
                extremes[side].push_back(edge);
            }
        }
        std::vector<double> ratios;
        for (std::size_t i=0;i<target.size();++i) {
            if (!std::isfinite(extremes[0][i]) || !std::isfinite(extremes[1][i])) continue;
            const auto aa=a.at(source[i]),bb=b.at(source[i]);
            ratios.push_back((extremes[0][i]-extremes[1][i])/(aa[0]+aa[1]-bb[0]+bb[1]));
        }
        if (ratios.size()>=3) shoulderScale_=std::max(scale_,median(std::move(ratios)));
    }

    const M40Slices section(baseMeshes);
    rows_=section.rows();
    const auto chest=midpoint(stock.parts.at("Breasts.L").pivot,stock.parts.at("Breasts.R").pivot)[1];
    std::vector<double> prior;
    std::vector<XY> centers;
    std::vector<std::uint8_t> lock;
    for (const auto y : rows_) {
        const auto sample=section.at(y);
        prior.push_back(sample[1]*scale_);
        centers.push_back({interpolate(y,sourceRows_,axis_)+sample[0]*scale_,height(y)});
        lock.push_back(!crotchDrawing && y>=hipTop);
    }
    const std::vector<XY> normals(rows_.size(),{1.,0.});
    const auto fitted=fitVisible(art.torso.get(),centers,normals,prior,{},7.5,lock,true,rows_);
    depth_.assign(rows_.size(),scale_);
    for (std::size_t i=0;i<rows_.size();++i) {
        const auto w=ease((rows_[i]-shoulderStock)/(chest-shoulderStock));
        width_.push_back(scale_*(1.+w*(fitted.widths[i]/prior[i]-1.)));
        offset_.push_back(w*(fitted.centers[i][0]-centers[i][0]));
    }
    if (crotchDrawing) {
        const M40Slices whole(std::array{torsoMesh.view(),hipMesh.view(),leftLegMesh.view(),rightLegMesh.view()});
        std::vector<double> target;
        for (const auto y : rows_) target.push_back(height(y));
        const auto painted=paintedUnionExtents(std::array{art.pelvis.get(),art.legs[0].mask.get(),art.legs[1].mask.get()},target);
        std::vector<double> scales;
        for (std::size_t i=0;i<rows_.size();++i)
            if (rows_[i]>=thighStock && painted[i][1]>painted[i][0])
                scales.push_back((painted[i][1]-painted[i][0])/(whole.at(rows_[i])[1]*2.));
        const auto hipScale=scales.empty()?scale_:median(std::move(scales));
        for (std::size_t i=0;i<rows_.size();++i) {
            width_[i]=mix(width_[i],hipScale,ease((rows_[i]-hipTop)/(crotchStock-hipTop)));
            offset_[i]*=1.-ease((rows_[i]-chest)/(waistStock-chest));
        }
    } else {
        std::vector<double> scales;
        if (art.skirt) for (std::size_t side=0;side<2;++side) {
            const auto& leg=art.legs[side];
            if (!leg.mask || crotch>=knees_[side].point[1]) continue;
            const auto modelKnee=stock.parts.at(side?"Lower Leg.R":"Lower Leg.L").pivot[1];
            const auto cap=side?capRight:capLeft;
            const M40Slices legProfile(std::array{side?rightLegMesh.view():leftLegMesh.view()});
            auto y=linspace(crotch,knees_[side].point[1],98);
            y.pop_back();
            const auto extents=paintedUnionExtents(std::array{leg.mask.get()},y);
            std::vector<double> ratios;
            std::size_t exposed=0;
            double first=inf;
            for (std::size_t i=0;i<y.size();++i) {
                const auto [l,r]=extents[i];
                if (r<=l || art.skirt->contains({l,y[i]}) || art.skirt->contains({r-1.,y[i]})) continue;
                ++exposed;
                const auto at=mix(crotchStock,modelKnee,(y[i]-crotch)/(knees_[side].point[1]-crotch));
                first=std::min(first,at);
                if (at<=first+cap[1]-cap[0]) ratios.push_back((r-l)/(2.*legProfile.at(at)[1]));
            }
            if (exposed>=3 && !ratios.empty()) scales.push_back(median(std::move(ratios)));
        }
        const auto hipScale=scales.empty()?scale_:std::accumulate(scales.begin(),scales.end(),0.)/scales.size();
        for (std::size_t i=0;i<rows_.size();++i) {
            const auto blend=ease((rows_[i]-chest)/(waistStock-chest));
            width_[i]=mix(width_[i],hipScale,blend);
            if (waistDrawing) depth_[i]=mix(depth_[i],hipScale,blend);
            offset_[i]*=1.-blend;
        }
    }
    for (std::size_t i=0;i<rows_.size();++i) {
        const auto weight=ease((rows_[i]-neckStock)/(shoulderStock-neckStock))*
            (1.-ease((rows_[i]-shoulderStock)/(chest-shoulderStock)));
        width_[i]+=weight*(shoulderScale_-scale_);
    }
    if (art.torso) details_["authored_body_reference"]=layers(*art.torso);
    limitTrunkWidth(section,j,art,chest);
}

void TrunkRegistration::limitTrunkWidth(const M40Slices& section,const Joints& j,const TrunkArtwork& art,double ribs) {
    if (art.cover.empty()) return;
    std::vector<double> sourceX,axis,heights,radius,x,spacing;
    std::vector<bool> authored;
    for (const auto y : rows_) {
        const auto sample=section.at(y);
        const auto joined=!joinRows_.empty() && joinRows_.front()<y && y<joinRows_.back();
        sourceX.push_back(joined?interpolate(y,joinRows_,joinAfter_[0]):sample[0]);
        axis.push_back(interpolate(y,sourceRows_,axis_));
        const auto i=x.size();
        heights.push_back(height(y));
        radius.push_back(width_[i]*(joined?interpolate(y,joinRows_,joinAfter_[1]):sample[1]));
        x.push_back(axis.back()+sourceX.back()*width_[i]+offset_[i]);
        const auto body=art.torso?paintedCenterExtents(*art.torso,{x.back(),heights.back()}):XY{inf,-inf};
        const auto width=body[1]-body[0];
        authored.push_back(width>=.96*radius.back() && width<=3.46*radius.back());
        if (i) spacing.push_back(heights[i]-heights[i-1]);
    }
    const auto margin=std::max(1.,median(spacing));
    const auto chest=j.at("Chest")[1];
    const auto rib=(chest+midpoint(j.at("UpperArm.L"),j.at("UpperArm.R"))[1])*.5;
    const auto top=pelvisDetails_.at("hip_top_y_px").to_number<double>();
    const auto thigh=pelvisDetails_.at("thigh_axis_y_px").to_number<double>();
    const auto firstY=static_cast<int>(std::floor(heights.front()));
    const auto lastY=static_cast<int>(std::ceil(heights.back()));
    const auto count=rows_.size();
    std::vector<double> required(count);
    boost::json::object evidence;
    for (const auto& mask : art.cover) {
        if (!mask) continue;
        std::vector<XY> dense;
        std::vector<double> asymmetry,widths,centerAsymmetry;
        for (auto y=firstY;y<=lastY;++y) {
            const auto center=interpolate(y,heights,x);
            const auto [l,r]=paintedCenterExtents(*mask,{center,double(y)});
            dense.push_back({l,r});
            const auto w=r-l;
            // The contraction uses the narrower side. Require the same bilateral
            // coverage here so an off-axis fragment cannot pinch the whole trunk.
            const auto supported=std::min(center-l,r-center)>margin &&
                2.*std::min(center-l,r-center)>=.96*interpolate(y,heights,radius);
            asymmetry.push_back(supported?(l+r-2.*center)/w:inf);
            if (supported && rib<=y && y<=top) {
                widths.push_back(w);
                centerAsymmetry.push_back(asymmetry.back());
            }
        }
        if (widths.empty()) continue;
        const auto typical=median(centerAsymmetry);
        for (auto& value : centerAsymmetry) value=std::abs(value-typical);
        const auto tolerance=std::max(3.*1.4826*median(centerAsymmetry),2.*margin/median(widths));
        const auto visible=[&](int y) { return std::abs(asymmetry[y-firstY]-typical)<=tolerance; };
        std::vector<XY> sides(count,{inf,-inf});
        std::vector<bool> supported(count);
        for (std::size_t i=0;i<count;++i) {
            if (!visible(static_cast<int>(std::nearbyint(heights[i])))) continue;
            auto l=-inf,r=inf;
            const auto lower=static_cast<int>(std::floor(heights[i?i-1:0]));
            const auto upper=static_cast<int>(std::ceil(heights[std::min(i+1,count-1)]));
            for (auto y=lower;y<=upper;++y) if (visible(y)) {
                l=std::max(l,dense[y-firstY][0]);
                r=std::min(r,dense[y-firstY][1]);
            }
            sides[i]={l,r};
            const auto half=std::min(x[i]-l,r-x[i]);
            supported[i]=half>margin && 2.*half>=.96*radius[i];
        }
        boost::json::array intervals;
        for (std::size_t start=0;start<count;) {
            if (!supported[start]) { ++start; continue; }
            auto stop=start+1;
            while (stop<count && supported[stop]) ++stop;
            const auto begin=std::max(heights[start],rib),end=std::min(heights[stop-1],thigh);
            if (stop-start>=4 && heights[stop-1]>=chest && heights[start]<top && end>begin) {
                const auto padding=std::max(margin,std::min(heights[start+2]-heights[start],(end-begin)*.25));
                bool active=false;
                for (std::size_t i=start;i<stop;++i) if (!authored[i]) {
                    const auto weight=ease((heights[i]-begin)/padding)*ease((end-heights[i])/padding);
                    const auto allowed=std::min(x[i]-sides[i][0],sides[i][1]-x[i])-margin;
                    const auto reduction=weight*std::max(0.,1.-allowed/radius[i]);
                    required[i]=std::max(required[i],reduction);
                    active=active || reduction>0.;
                }
                if (active) intervals.emplace_back(boost::json::array{begin,end});
            }
            start=stop;
        }
        if (!intervals.empty()) {
            std::string name;
            for (const auto& item : mask->names) { if (!name.empty()) name+=" / "; name+=item; }
            evidence[name]=std::move(intervals);
        }
    }
    if (evidence.empty()) return;
    const auto spread=std::max(2,static_cast<int>(std::nearbyint((sourceRows_[2]-ribs)/(4.*(rows_[1]-rows_[0])))));
    // Use a cosine-smoothed maximum envelope so the required inset is retained.
    std::vector<double> envelope(count),weights;
    for (std::size_t i=0;i<count;++i) {
        const auto lo=std::max(0,static_cast<int>(i)-spread);
        const auto hi=std::min(static_cast<int>(count)-1,static_cast<int>(i)+spread);
        envelope[i]=*std::max_element(required.begin()+lo,required.begin()+hi+1);
    }
    for (int i=-spread;i<=spread;++i) weights.push_back(1.+std::cos(std::numbers::pi*i/spread));
    const auto sum=std::accumulate(weights.begin(),weights.end(),0.);
    double maximum=0.;
    for (std::size_t i=0;i<count;++i) {
        double contraction=0.;
        for (int k=-spread;k<=spread;++k)
            contraction+=weights[k+spread]*envelope[std::clamp(static_cast<int>(i)+k,0,static_cast<int>(count)-1)];
        auto distance=std::numeric_limits<double>::infinity();
        for (std::size_t row=0;row<count;++row)
            if (authored[row]) distance=std::min(distance,std::abs(double(i)-double(row)));
        contraction*=ease(distance/(2.*spread))/sum;
        maximum=std::max(maximum,radius[i]*contraction);
        width_[i]*=1.-contraction;
        offset_[i]=x[i]-axis[i]-sourceX[i]*width_[i];
    }
    details_["clothing_containment"]=boost::json::object{{"source_intervals_px",std::move(evidence)},
        {"inset_px",margin},{"maximum_inward_fit_px",maximum}};
}

double TrunkRegistration::height(double sourceY) const { return (*height_)(sourceY); }

XY TrunkRegistration::scalesAt(double y) const {
    return {interpolate(y,rows_,width_),interpolate(y,rows_,depth_)};
}

XYZ TrunkRegistration::warp(XYZ source) const {
    const auto y=source[1];
    if (!joinRows_.empty() && y>joinRows_.front() && y<joinRows_.back()) {
        std::array<double,4> before{},after{};
        for (std::size_t i=0;i<4;++i) {
            before[i]=interpolate(y,joinRows_,joinBefore_[i]);
            after[i]=interpolate(y,joinRows_,joinAfter_[i]);
        }
        source[0]=after[0]+(source[0]-before[0])*after[1]/before[1];
        source[2]=after[2]+(source[2]-before[2])*(after[3]-after[2])/(before[3]-before[2]);
    }
    const auto x=interpolate(y,sourceRows_,axis_);
    return {x+source[0]*interpolate(y,rows_,width_)+interpolate(y,rows_,offset_),
        height(y),source[2]*interpolate(y,rows_,depth_)};
}

void TrunkRegistration::setJoinedNormals(Surface& surface) const {
    if (joinRows_.empty()) return;
    std::vector<double> y;
    std::array<std::vector<double>,2> mid,width,tangent,expansion;
    for (std::size_t i=0;i<joinRows_.size();++i) {
        const auto x=joinAfter_[0][i],r=joinAfter_[1][i],back=joinAfter_[2][i],front=joinAfter_[3][i];
        const auto a=warp({x-r,joinRows_[i],back}),b=warp({x+r,joinRows_[i],front});
        y.push_back(a[1]);
        for (std::size_t k=0;k<2;++k) {
            mid[k].push_back((a[k*2]+b[k*2])*.5);
            width[k].push_back((b[k*2]-a[k*2])*.5);
        }
    }
    const auto gradient=[&](const std::vector<double>& values) {
        std::vector<double> result{(values[1]-values[0])/(y[1]-y[0])};
        for (std::size_t i=1;i+1<y.size();++i) {
            const auto a=y[i]-y[i-1],b=y[i+1]-y[i];
            result.push_back(-b*values[i-1]/(a*(a+b))+(b-a)*values[i]/(a*b)+a*values[i+1]/(b*(a+b)));
        }
        result.push_back((values.back()-values[values.size()-2])/(y.back()-y[y.size()-2]));
        return result;
    };
    for (std::size_t k=0;k<2;++k) {
        tangent[k]=gradient(mid[k]);
        expansion[k]=gradient(width[k]);
    }
    for (std::size_t i=0;i<surface.points.size();++i) {
        const auto p=surface.points[i];
        if (!(y.front()<p[1] && p[1]<y.back())) continue;
        XY radial{},gradient{};
        auto along=0.;
        for (std::size_t k=0;k<2;++k) {
            const auto span=interpolate(p[1],y,width[k]);
            radial[k]=(p[k*2]-interpolate(p[1],y,mid[k]))/span;
            gradient[k]=radial[k]/span;
            along+=gradient[k]*(interpolate(p[1],y,tangent[k])+radial[k]*interpolate(p[1],y,expansion[k]));
        }
        const auto magnitude=std::max(std::numeric_limits<double>::epsilon(),
            std::hypot(gradient[0],along,gradient[1]));
        const XYZ shared{gradient[0]/magnitude,along/magnitude,gradient[1]/magnitude};
        const auto t=(p[1]-y.front())/(y.back()-y.front());
        const auto weight=std::pow(std::sin(std::numbers::pi*t),2.)*ease(2.*std::hypot(radial[0],radial[1])-1.);
        auto& n=surface.normals[i];
        for (std::size_t k=0;k<3;++k) n[k]=mix(n[k],shared[k],weight);
        const auto length=std::max(std::numeric_limits<double>::epsilon(),std::hypot(n[0],n[1],n[2]));
        for (auto& v : n) v/=length;
    }
}

RegisteredLeg registerLeg(const Template& stock,const TrunkRegistration& trunk,const Joints& joints,
    char side,MaskPtr skin,MaskPtr outline,MaskPtr skirt,MaskPtr foot,XYZ ankle,const FootRegistration* shoe,
    const Mask* hipCover) {
    const auto suffix=std::string(".")+side;
    const auto& upper=stock.parts.at("Upper Leg"+suffix);
    const auto& lower=stock.parts.at("Lower Leg"+suffix);
    const auto& footPart=stock.parts.at("Foot"+suffix);
    const auto fittedKnee=trunk.knees()[side=='L'?0:1];
    const auto root=trunk.warp(upper.pivot);
    if (shoe) {
        const auto fitted=shoe->warp(footPart.pivot);
        ankle=fitted;
    }
    auto knee=fittedKnee.point;
    knee[2]=root[2]+(lower.pivot[2]-upper.pivot[2])*trunk.scale();
    const auto sourceJoints=std::array{upper.pivot,lower.pivot,footPart.pivot};
    const auto targetJoints=std::array{root,knee,ankle};
    const auto sy=linspace(yRange(upper)[0],yRange(lower)[1],82);
    const StockSlice a(upper),b(lower);
    const M40Slices shape(std::array{a.view(),b.view()});
    const auto crotch=trunk.stockCrotchY();
    const auto thighScale=trunk.scalesAt(crotch);
    std::vector<double> sourceLevels{upper.pivot[1],lower.pivot[1],footPart.pivot[1]};
    std::vector<double> targetLevels{root[1],knee[1],ankle[1]};
    const auto fittedCrotch=trunk.pelvisDetails().at("crotch_y_px").to_number<double>();
    if (root[1]<fittedCrotch && fittedCrotch<knee[1]) {
        sourceLevels.insert(sourceLevels.begin()+1,crotch);
        targetLevels.insert(targetLevels.begin()+1,fittedCrotch);
    }
    const SmoothMap y(sourceLevels,targetLevels),x({root[1],knee[1],ankle[1]},{root[0],knee[0],ankle[0]});
    std::vector<XY> centers;
    std::vector<double> raw,prior;
    std::vector<std::uint8_t> lock;
    const std::vector<XY> normals(sy.size(),{1.,0.});
    for (const auto station : sy) {
        const auto height=y(station);
        centers.push_back({x(height),height});
        raw.push_back(std::max(shape.at(station)[1],.014));
        prior.push_back(raw.back()*thighScale[0]);
        lock.push_back(station<=crotch);
    }
    const std::array covers{trunk.hasPaintedCrotch()?nullptr:skirt.get(),foot.get()};
    const auto fitted=fitVisible(outline.get(),centers,normals,prior,covers,7.5,lock,true,sy);
    std::vector<double> measured;
    if (outline) {
        const auto observations=observedSections(*outline,centers,normals,2.*(*std::max_element(prior.begin(),prior.end())));
        const auto cap=yRange(stock.parts.at("Knee Plate"+suffix))[1];
        for (std::size_t i=0;i<sy.size();++i) {
            const auto [left,right]=observations[i];
            if (!(sy[i]>cap && sy[i]<footPart.pivot[1] && std::isfinite(left) && right>left)) continue;
            const XY first{centers[i][0]+left,centers[i][1]},last{centers[i][0]+right,centers[i][1]};
            if (std::none_of(covers.begin(),covers.end(),[&](const auto* layer) {
                return layer && (layer->contains(first) || layer->contains(last));
            })) measured.push_back((right-left)/(2.*raw[i]));
        }
    }
    const auto shinWidth=measured.size()>=3?median(std::move(measured)):thighScale[0];
    auto calf=lower.pivot[1];
    double widest=-inf;
    for (std::size_t i=0;i<sy.size();++i) if (sy[i]>lower.pivot[1] && sy[i]<footPart.pivot[1] && raw[i]>widest) {
        widest=raw[i];
        calf=sy[i];
    }
    const auto hip=yRange(stock.parts.at("Lower Hip"));
    const auto blendEnd=std::min(lower.pivot[1],crotch+(hip[1]-hip[0])*.5);
    LegRegistration registration(std::move(sourceLevels),std::move(targetLevels),sourceJoints,targetJoints,
        shape,thighScale,{shinWidth,trunk.scale()},{lower.pivot[1],calf},blendEnd);
    std::array<std::size_t,2> outlineCount{};
    if (outline) {
        std::array<std::vector<double>,2> observedStations,observedWidth,observedCenter;
        for (std::size_t i=0;i<sy.size();++i) {
            if (sy[i]<=crotch || sy[i]>=footPart.pivot[1]) continue;
            const auto scale=registration.scalesAt(sy[i])[0];
            const auto h=centers[i][1];
            const auto middle=centers[i][0]+(shape.at(sy[i])[0]-registration.sourceCenter(sy[i]))*scale;
            const auto [left,right]=paintedCenterExtents(*outline,{middle,h});
            const auto radius=(right-left)*.5, center=(left+right)*.5;
            const auto priorRadius=raw[i]*scale;
            if (!(radius>=.48*priorRadius && radius<=1.73*priorRadius &&
                std::abs(center-middle)<=1.08*priorRadius)) continue;
            const auto covered=[&](const Mask* mask) {
                return mask && (mask->contains({mix(middle,left,.95),h}) ||
                    mask->contains({mix(middle,right,.95),h}));
            };
            if (covered(skirt.get()) || covered(hipCover) || covered(foot.get())) continue;
            const auto sideOfKnee=sy[i]<lower.pivot[1]?0:1;
            observedStations[sideOfKnee].push_back(sy[i]);
            observedWidth[sideOfKnee].push_back(radius/raw[i]-scale);
            observedCenter[sideOfKnee].push_back(center-middle);
        }
        for (std::size_t i=0;i<2;++i)
            if (observedStations[i].size()>=3) outlineCount[i]=observedStations[i].size();
        if (outlineCount[0] || outlineCount[1]) {
            std::vector<double> stations,width,center;
            for (std::size_t i=0;i<2;++i) if (outlineCount[i]) {
                stations.insert(stations.end(),observedStations[i].begin(),observedStations[i].end());
                width.insert(width.end(),observedWidth[i].begin(),observedWidth[i].end());
                center.insert(center.end(),observedCenter[i].begin(),observedCenter[i].end());
            }
            const auto start=outlineCount[0]?crotch:lower.pivot[1];
            const auto seated=outlineCount[0]?blendEnd:calf;
            const auto end=outlineCount[1]?footPart.pivot[1]:calf;
            const auto fade=outlineCount[1]?std::min(end-2.*(sy[1]-sy[0]),yRange(footPart)[0]):lower.pivot[1];
            std::array<std::vector<double>,2> correction;
            for (std::size_t axis=0;axis<2;++axis) {
                std::vector<double> extension;
                for (const auto station : sy)
                    extension.push_back(interpolate(station,stations,axis?center:width));
                correction[axis]=regularize(extension,extension,std::vector<double>(sy.size(),1.),7.5);
                for (std::size_t i=0;i<sy.size();++i)
                    correction[axis][i]*=ease((sy[i]-start)/(seated-start))*ease((end-sy[i])/(end-fade));
            }
            registration.setOutline(sy,std::move(correction));
        }
    }
    std::vector<double> radius,depth,front;
    for (std::size_t i=0;i<sy.size();++i) {
        radius.push_back(raw[i]*registration.scalesAt(sy[i])[0]);
        depth.push_back(registration.depth(sy[i],shape.at(sy[i])[2]));
        front.push_back(radius.back()*.68);
    }
    const auto& boneShin=joints.at("Shin"+suffix);
    auto guide=makeLoft("Leg"+suffix,outline?outline:skin,"anatomy",
        {std::move(centers),normals,std::move(radius),std::move(depth)},front,front,
        {{"sampled_sections",sy.size()},{"visible_boundary_samples",fitted.visibleBoundaries},
         {"sections_with_two_visible_boundaries",fitted.completeSections},{"prior_only_sections",fitted.priorOnlySections},
         {"continuation","same M40 section profile across the hip, knee and covered artwork"},
         {"knee_anchor_px",boost::json::array{knee[0],knee[1]}},{"knee_source",fittedKnee.source},
         {"bone_shin_px",boost::json::array{boneShin[0],boneShin[1]}},
         {"thigh_section_scale",boost::json::array{thighScale[0],thighScale[1]}},
         {"shin_section_scale",boost::json::array{shinWidth,trunk.scale()}}});
    for (std::size_t i=0;i<2;++i) if (outlineCount[i])
        guide.details[i?"shin_outline":"thigh_outline"]=boost::json::object{
            {"source_layers",layers(*outline)},{"visible_sections",outlineCount[i]}};
    return {std::move(registration),std::move(guide)};
}

FootRegistration registerFoot(const Template& model,char side,const Surface& guide,double start,double trunkScale) {
    const auto& foot=model.parts.at(std::string("Foot.")+side);
    const StockSlice mesh(foot);
    if (!guide.sections) throw std::invalid_argument("The foot guide has no chart");
    return {M40Slices(std::array{mesh.view()}),yRange(foot),*guide.sections,start,trunkScale,foot.pivot[2],foot.pivot[1]};
}

XYZ fittedLeg(const TrunkRegistration& trunk,const LegRegistration& leg,XYZ source) {
    return skinBetween(trunk.warp(source),leg.warp(source),source[1],trunk.stockCrotchY(),leg.attachmentEnd());
}
}
