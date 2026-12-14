#include "painted_geometry.hpp"

namespace nijigenerate::autorig::fit3d::detail {
XY paintedCenterExtents(const Mask& mask,XY center) {
    const auto x=static_cast<int>(std::floor(center[0]))-mask.box[0];
    const auto y=static_cast<int>(std::floor(center[1]))-mask.box[1];
    const auto width=static_cast<int>(mask.image.width);
    const auto alpha=[&](int column) { return mask.image.rgba[(y*mask.image.width+column)*4+3]; };
    if (y<0 || y>=static_cast<int>(mask.image.height) || x<0 || x>=width || alpha(x)<96) {
        const auto missing=std::numeric_limits<double>::quiet_NaN();
        return {missing,missing};
    }
    auto left=x,right=x+1;
    while (left>0 && alpha(left-1)>=96) --left;
    while (right<width && alpha(right)>=96) ++right;
    return {double(mask.box[0]+left),double(mask.box[0]+right)};
}

namespace {
XY rowSpan(const Mask& mask,int y) {
    const auto row=y-mask.box[1];
    if (row<0 || row>=static_cast<int>(mask.image.height)) return {inf,-inf};
    XY result{inf,-inf};
    for (std::size_t x=0;x<mask.image.width;++x)
        if (mask.image.rgba[(row*mask.image.width+x)*4+3]>=96) {
            result[0]=std::min(result[0],double(mask.box[0])+x);
            result[1]=double(mask.box[0])+x+1.;
        }
    return result;
}

double height(const Part& part) {
    const auto [lo,hi]=std::minmax_element(part.vertices.begin(),part.vertices.end(),
        [](XYZ a,XYZ b){return a[1]<b[1];});
    return (*hi)[1]-(*lo)[1];
}

std::vector<double> regularized(const std::vector<double>& values,double amount) {
    return regularize(values,values,std::vector<double>(values.size(),1.),amount);
}

std::optional<double> splitKnee(std::span<const MaskPtr> layers,double span) {
    if (layers.size()!=2) return {};
    auto upper=layers[0].get(),lower=layers[1].get();
    if (upper->box[1]>lower->box[1]) std::swap(upper,lower);
    const auto first=lower->box[1],last=upper->box[3],overlap=last-first;
    if (overlap<=0 || overlap>=2.*span) return {};
    const auto step=std::max(1,static_cast<int>(std::nearbyint(span/128.)));
    std::vector<double> rows,validRows,width;
    for (auto y=first;y<last;y+=step) {
        rows.push_back(y);
        const auto [left,right]=rowSpan(*upper,y);
        if (right>left) { validRows.push_back(y); width.push_back(right-left); }
    }
    if (validRows.empty()) return {};
    std::vector<double> outline;
    for (const auto y : rows) outline.push_back(interpolate(y,validRows,width));
    outline=regularized(outline,115.);
    const auto stride=std::max<std::size_t>(1,std::nearbyint(span/(6.*step)));
    double best=-inf,y=0.;
    for (std::size_t i=stride;i+stride<rows.size();++i) {
        if (rows[i]<first+overlap/4. || rows[i]>last-overlap/4.) continue;
        const auto taper=2.*outline[i]-outline[i-stride]-outline[i+stride];
        if (taper>best) { best=taper; y=rows[i]; }
    }
    if (best>std::max(2.,median(outline)*.02)) return y;
    return {};
}

Knee artworkKnee(const Template& model,const Joints& joints,char side,const LegEvidence& evidence) {
    const auto suffix=std::string(".")+side;
    const auto hip=joints.at("Thigh"+suffix),shin=joints.at("Shin"+suffix),foot=joints.at("Foot"+suffix);
    if (foot[1]<=hip[1]) return {shin,"INX shin joint"};
    const auto upper=model.parts.at("Upper Leg"+suffix).pivot[1];
    const auto lower=model.parts.at("Lower Leg"+suffix).pivot[1], ankle=model.parts.at("Foot"+suffix).pivot[1];
    const auto legHeight=foot[1]-hip[1];
    const auto nominal=hip[1]+(lower-upper)/(ankle-upper)*legHeight;
    const auto span=height(model.parts.at("Knee Plate"+suffix))/(ankle-upper)*legHeight;
    Knee result{shin,"M40 femur-to-shin ratio and INX joint"};
    result.point[1]=(nominal+shin[1])*.5;
    if (!evidence.mask) return result;
    const auto& mask=*evidence.mask;
    std::vector<double> rows,center,width;
    for (const auto sample : linspace(std::max(double(mask.box[1]),std::min(nominal,shin[1])-span),
        std::min(mask.box[3]-1.,std::max(nominal,shin[1])+span),185)) {
        const auto y=std::nearbyint(sample);
        if (!rows.empty() && rows.back()==y) continue;
        const auto [left,right]=rowSpan(mask,static_cast<int>(y));
        if (right>left) { rows.push_back(y); center.push_back((left+right)*.5); width.push_back(right-left); }
    }
    if (rows.size()<17) return result;
    if (const auto cap=splitKnee(evidence.layers,span)) {
        result.point[0]=interpolate(*cap,rows,center);
        result.point[1]=*cap;
        result.source="overlapping upper/lower silhouettes and cut-edge taper";
        return result;
    }
    center=regularized(center,115.);
    width=regularized(width,115.);
    std::vector<double> spacing;
    for (std::size_t i=1;i<rows.size();++i) spacing.push_back(rows[i]-rows[i-1]);
    const auto window=span/4.;
    const auto stride=std::max<std::size_t>(1,std::nearbyint(window/median(std::move(spacing))));
    const auto offset=hip[0]-joints.at("Pelvis")[0];
    const auto outward=(offset>0.)-(offset<0.);
    std::vector<double> signal;
    for (std::size_t i=stride;i+stride<rows.size();++i) {
        const auto before=std::atan2(outward*(center[i]-center[i-stride]),rows[i]-rows[i-stride]);
        const auto after=std::atan2(outward*(center[i+stride]-center[i]),rows[i+stride]-rows[i]);
        const auto bend=std::max(0.,after-before)*window;
        const auto reverse=std::min(std::max(0.,-before),std::max(0.,after))*window;
        const auto narrow=std::max(0.,std::min(width[i-stride],width[i+stride])-width[i]);
        const auto flare=std::max(0.,width[i-stride]+width[i+stride]-2.*width[i]);
        signal.push_back(2.*bend+4.*reverse+.3*narrow+.12*flare);
    }
    if (signal.empty()) return result;
    const auto penalty=.5+median(signal);
    std::size_t peak=0;
    double best=-inf;
    for (std::size_t i=0;i<signal.size();++i) {
        const auto y=rows[i+stride];
        const auto distance=std::min(std::abs(y-nominal),std::abs(y-shin[1]))/span;
        const auto score=signal[i]-penalty*distance*distance;
        if (score>best) { best=score; peak=i; }
    }
    if (signal[peak]<std::max(2.,median(width)*.02)) {
        result.point[0]=interpolate(result.point[1],rows,center);
        return result;
    }
    result.point[0]=center[peak+stride];
    result.point[1]=rows[peak+stride]+.5;
    result.source="PSD outline width and centerline turn";
    return result;
}
}

std::vector<XY> paintedUnionExtents(std::span<const Mask* const> masks,std::span<const double> heights) {
    std::vector<XY> result(heights.size(),{inf,-inf});
    for (const auto* mask : masks) if (mask)
        for (std::size_t i=0;i<heights.size();++i) {
            const auto [left,right]=rowSpan(*mask,static_cast<int>(std::floor(heights[i])));
            result[i][0]=std::min(result[i][0],left);
            result[i][1]=std::max(result[i][1],right);
        }
    return result;
}

std::optional<XY> paintedCrotch(const Mask* body,const std::array<MaskPtr,2>& legs,double pelvisX) {
    if (!body || !legs[0] || !legs[1]) return {};
    auto leftMask=legs[0].get(),rightMask=legs[1].get();
    if (leftMask->box[0]+leftMask->box[2]>rightMask->box[0]+rightMask->box[2]) std::swap(leftMask,rightMask);
    const auto y=body->box[3]-1;
    const auto left=rowSpan(*leftMask,y)[1],right=rowSpan(*rightMask,y)[0];
    if (!(body->box[0]<=left && left<right && right<=body->box[2] && left<=pelvisX && pelvisX<=right))
        return {};
    int lastFull=-1,lastAny=-1;
    double columnMean=0.;
    for (std::size_t row=0;row<body->image.height;++row) {
        double sum=0.;
        int count=0;
        for (auto x=static_cast<int>(left);x<static_cast<int>(right);++x)
            if (body->image.rgba[(row*body->image.width+x-body->box[0])*4+3]>=96) {
                ++count; sum+=x;
            }
        if (count==right-left) lastFull=static_cast<int>(row);
        if (count) { lastAny=static_cast<int>(row); columnMean=sum/count; }
    }
    if (lastFull<0 || double(body->image.height)-lastFull-1.>right-left) return {};
    return XY{columnMean+.5,double(body->box[1])+lastAny+1.};
}

std::optional<double> paintedWaist(const Mask* body,XYZ chest,XYZ spine) {
    if (!body) return {};
    const auto begin=std::max(double(body->box[1]),chest[1]),end=std::min(body->box[3]-1.,spine[1]);
    if (end<=begin) return {};
    std::vector<double> rows,width;
    for (const auto sample : linspace(begin,end,121)) {
        const auto y=std::nearbyint(sample);
        if (!rows.empty() && rows.back()==y) continue;
        const auto [left,right]=rowSpan(*body,static_cast<int>(y));
        const auto x=mix(chest[0],spine[0],std::clamp((y-chest[1])/(spine[1]-chest[1]),0.,1.));
        if (!(left<x && right>x)) return {};
        rows.push_back(y);
        width.push_back(right-left);
    }
    if (rows.size()<5) return {};
    width=regularized(width,7.5);
    const auto i=std::min_element(width.begin(),width.end())-width.begin();
    if (i==0 || static_cast<std::size_t>(i)+1==rows.size() ||
        std::min(width.front(),width.back())-width[i]<2.) return {};
    return rows[i];
}

std::array<Knee,2> artworkKnees(const Template& model,const Joints& joints,
    const std::array<LegEvidence,2>& evidence) {
    std::array knees{artworkKnee(model,joints,'L',evidence[0]),artworkKnee(model,joints,'R',evidence[1])};
    if (!evidence[0].mask || !evidence[1].mask) return knees;
    std::array<double,2> span{},deviation{};
    double contact=0.;
    for (std::size_t i=0;i<knees.size();++i) {
        const auto side=i?".R":".L";
        const auto key=[side](std::string_view name){return std::string(name)+side;};
        span[i]=joints.at(key("Foot"))[1]-joints.at(key("Thigh"))[1];
        deviation[i]=(knees[i].point[1]-joints.at(key("Shin"))[1])/span[i];
        contact+=height(model.parts.at(key("Knee Plate")))/
            (model.parts.at(key("Foot")).pivot[1]-model.parts.at(key("Upper Leg")).pivot[1]);
    }
    contact*=.125;
    const auto average=(deviation[0]+deviation[1])*.5;
    for (std::size_t i=0;i<knees.size();++i) {
        const auto difference=deviation[i]-average;
        const auto correction=std::clamp(difference,-contact,contact)-difference;
        if (std::abs(correction)<=std::numeric_limits<double>::epsilon()) continue;
        auto& p=knees[i].point;
        p[1]+=span[i]*correction;
        const auto& mask=*evidence[i].mask;
        const auto y=std::clamp(static_cast<int>(p[1]-mask.box[1]),0,static_cast<int>(mask.image.height)-1);
        const auto [left,right]=rowSpan(mask,y+mask.box[1]);
        if (right>left) p[0]=(left+right)*.5;
    }
    return knees;
}
}
