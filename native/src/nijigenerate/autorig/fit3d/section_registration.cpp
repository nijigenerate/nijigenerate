#include "geometry.hpp"

#include <stdexcept>

namespace nijigenerate::autorig::fit3d::detail {
std::vector<double> regularize(std::span<const double> observed, std::span<const double> target,
    std::span<const double> confidence, double smoothing, double ridge) {
    const auto size=observed.size();
    if (target.size()!=size || confidence.size()!=size)
        throw std::invalid_argument("Section regularization streams have different lengths");
    std::vector<double> diagonal(size), first(size), second(size), rhs(size);
    for (std::size_t i=0;i<size;++i) diagonal[i]=confidence[i]+ridge;
    for (std::size_t i=0;i+2<size;++i) {
        diagonal[i]+=smoothing;
        diagonal[i+1]+=4.*smoothing;
        diagonal[i+2]+=smoothing;
        first[i+1]-=2.*smoothing;
        first[i+2]-=2.*smoothing;
        second[i+2]+=smoothing;
    }
    // The second-difference normal matrix has two nonzero off-diagonals.
    for (std::size_t i=0;i<size;++i) {
        rhs[i]=(std::isfinite(observed[i])?observed[i]:0.)*confidence[i]+ridge*target[i];
        if (i>=2) {
            second[i]/=diagonal[i-2];
            first[i]-=second[i]*first[i-1]*diagonal[i-2];
            diagonal[i]-=second[i]*second[i]*diagonal[i-2];
            rhs[i]-=second[i]*rhs[i-2];
        }
        if (i>=1) {
            first[i]/=diagonal[i-1];
            diagonal[i]-=first[i]*first[i]*diagonal[i-1];
            rhs[i]-=first[i]*rhs[i-1];
        }
    }
    std::vector<double> result(size);
    for (auto i=size; i-- > 0;) {
        result[i]=rhs[i]/diagonal[i];
        if (i+1<size) result[i]-=first[i+1]*result[i+1];
        if (i+2<size) result[i]-=second[i+2]*result[i+2];
    }
    return result;
}

namespace {
XY move(XY point, XY normal, double distance) {
    return {point[0]+normal[0]*distance,point[1]+normal[1]*distance};
}

XY observedSection(const Mask& mask, XY center, XY normal, double search) {
    const auto missing=std::numeric_limits<double>::quiet_NaN();
    XY selected{missing,missing};
    double rank=inf;
    int start=-1;
    const auto step=search/90.;
    const auto station=[&](int i) { return i==180 ? search : -search+step*i; };
    const auto finish=[&](int end) {
        const auto a=station(start), b=station(end);
        const auto width=b-a;
        if (width<=search*.019) return;
        const auto score=std::max({0.,a,-b})-.12*width;
        if (score<rank) { rank=score; selected={a,b}; }
    };
    for (int i=0;i<=180;++i) {
        if (mask.contains(move(center,normal,station(i)))) {
            if (start<0) start=i;
        } else if (start>=0) {
            finish(i-1);
            start=-1;
        }
    }
    if (start>=0) finish(180);
    return selected;
}

}

std::vector<XY> observedSections(const Mask& mask,std::span<const XY> centers,
    std::span<const XY> normals,double width) {
    std::vector<XY> measurements;
    measurements.reserve(centers.size());
    for (std::size_t i=0;i<centers.size();++i)
        measurements.push_back(observedSection(mask,centers[i],normals[i],width));
    return measurements;
}

VisibleSections fitVisible(const Mask* mask, std::span<const XY> centers, std::span<const XY> normals,
    std::span<const double> prior, std::span<const Mask* const> occluders, double smoothing,
    std::span<const std::uint8_t> lock, bool followOutline, std::span<const double> stations) {
    const auto count=prior.size();
    if (!count || centers.size()!=count || normals.size()!=count ||
        (!lock.empty() && lock.size()!=count) || (!stations.empty() && stations.size()!=count))
        throw std::invalid_argument("Visible section geometry has inconsistent sizes");
    double search=*std::max_element(prior.begin(),prior.end())*2.;
    if (mask && followOutline) for (const auto center : centers)
        search=std::max({search,std::abs(center[0]-mask->box[0]),std::abs(center[0]-mask->box[2])});
    std::array<std::vector<double>,2> confidence, delta, target;
    for (auto* values : {&confidence,&delta,&target})
        for (auto& side : *values) side.resize(count);
    std::vector<double> observedStations, observedScales;
    std::vector<std::size_t> locked;
    const auto station=[&](std::size_t i) { return stations.empty() ? double(i) : stations[i]; };
    VisibleSections result;
    for (std::size_t i=0;i<count;++i) {
        const XY expected{-prior[i],prior[i]};
        const auto measured=mask ? observedSection(*mask,centers[i],normals[i],search) : expected;
        const auto radius=(measured[1]-measured[0])*.5, center=(measured[1]+measured[0])*.5;
        const bool fixed=!lock.empty() && lock[i];
        if (fixed) locked.push_back(i);
        const bool valid=mask && !fixed && std::isfinite(radius) && radius>=.48*prior[i] &&
            radius<=1.73*prior[i] && std::abs(center)<=1.08*prior[i];
        std::array<bool,2> trusted{};
        for (std::size_t side=0;side<2;++side) {
            const auto probe=move(centers[i],normals[i],measured[side]-expected[side]*.045);
            trusted[side]=valid && std::none_of(occluders.begin(),occluders.end(),
                [&](const auto* cover){return cover && cover->contains(probe);});
            delta[side][i]=std::clamp(measured[side]-expected[side],-.78*prior[i],.78*prior[i]);
        }
        const bool complete=trusted[0] && trusted[1];
        result.visibleBoundaries+=trusted[0]+trusted[1];
        result.completeSections+=complete;
        result.priorOnlySections+=!trusted[0] && !trusted[1];
        for (std::size_t side=0;side<2;++side) {
            confidence[side][i]=trusted[side] ? (complete && followOutline?smoothing:1.) : 0.;
            if (complete && followOutline) delta[side][i]=measured[side]-expected[side];
        }
        if (complete) {
            observedStations.push_back(station(i));
            observedScales.push_back(std::log(radius/prior[i]));
        }
    }
    if ((followOutline || !stations.empty()) && !observedStations.empty()) {
        std::vector<double> trend(count), ones(count,1.);
        for (std::size_t i=0;i<count;++i)
            trend[i]=interpolate(station(i),observedStations,observedScales);
        const auto outline=regularize(trend,trend,ones,smoothing);
        for (std::size_t i=0;i<count;++i) {
            target[1][i]=prior[i]*(std::exp(outline[i])-1.);
            target[0][i]=-target[1][i];
        }
    }
    const auto left=regularize(delta[0],target[0],confidence[0],smoothing);
    const auto right=regularize(delta[1],target[1],confidence[1],smoothing);
    result.widths.reserve(count);
    result.centers.reserve(count);
    for (std::size_t i=0;i<count;++i) {
        double weight=1.;
        if (!locked.empty()) {
            auto gap=count;
            for (const auto row : locked) gap=std::min(gap,(row>i?row-i:i-row));
            weight=ease(double(gap)/8.);
        }
        const auto l=-prior[i]+left[i]*weight, r=prior[i]+right[i]*weight;
        result.centers.push_back(move(centers[i],normals[i],(l+r)*.5));
        result.widths.push_back(std::max((r-l)*.5,.54*prior[i]));
    }
    return result;
}
}
