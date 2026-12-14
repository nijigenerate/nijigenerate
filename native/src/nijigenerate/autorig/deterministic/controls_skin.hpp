#pragma once

#include "controls_frame.hpp"
#include <cmath>
#include <initializer_list>

namespace nijigenerate::autorig::deterministic::controls_detail {

struct SkinProfile {
    Frame frame;
    compat::Slice<double> y, left, right;
    double temple = 0, eye = 0, mouth = 0;
    contracts::Point2 eyeSpan, mouthSpan;

    double midline(double level);
};

contracts::Point3 barycentric(contracts::Point2 point, contracts::Point2 first,
    contracts::Point2 second, contracts::Point2 third);
contracts::Point2 gridSample(compat::Slice<contracts::Point2> values,
    compat::Slice<double> xs, compat::Slice<double> ys, contracts::Point2 point);

template<class Pose>
contracts::Point2 projectedContourResidual(contracts::Point2 rest,contracts::Point2 inherited,
        contracts::Point2 target,bool dynamic,const Pose& pose) {
    using contracts::Point2;
    if (!dynamic) return {target[0]-inherited[0],target[1]-inherited[1]};
    const auto error=[&](Point2 p) {
        return std::hypot(target[0]-p[0],target[1]-p[1]);
    };
    auto best=rest;
    // A direct Part key precedes the dynamic grid. Invert the grid, keeping
    // the closest solution if the requested point is outside its domain.
    for (auto candidate : {rest,target}) {
        for (unsigned i=0;i<30;++i) {
            const auto at=pose(candidate);
            const Point2 residual{target[0]-at[0],target[1]-at[1]};
            const auto norm=std::hypot(residual[0],residual[1]);
            if (norm<error(pose(best))) best=candidate;
            if (norm<1.e-4) break;
            constexpr double h=.01;
            const auto dx=pose({candidate[0]+h,candidate[1]});
            const auto dy=pose({candidate[0],candidate[1]+h});
            const double a=(dx[0]-at[0])/h,b=(dy[0]-at[0])/h;
            const double c=(dx[1]-at[1])/h,d=(dy[1]-at[1])/h;
            const double determinant=a*d-b*c;
            const Point2 step=std::abs(determinant)>1.e-7 ?
                Point2{(d*residual[0]-b*residual[1])/determinant,
                    (a*residual[1]-c*residual[0])/determinant} : residual;
            bool moved=false;
            for (double scale=1.;scale>=1./64.;scale*=.5) {
                const Point2 next{candidate[0]+scale*step[0],candidate[1]+scale*step[1]};
                if (error(pose(next))<norm) {
                    candidate=next;
                    moved=true;
                    break;
                }
            }
            if (!moved) break;
        }
        if (error(pose(best))<1.e-4) break;
    }
    return {best[0]-rest[0],best[1]-rest[1]};
}

compat::Slice<bool> cheekSupport(compat::Slice<contracts::Point2> world,
    core::settings::SettingsJsonValue triangles, SkinProfile profile, int side);

} // namespace nijigenerate::autorig::deterministic::controls_detail

namespace nicxlive::core::d_runtime {
template<> struct SourceTypeSpellings<::nijigenerate::autorig::deterministic::controls_detail::SkinProfile> {
    inline static constexpr bool isNativeObject = false;
    inline static constexpr char qualifiedArgument[] = "(nijigenerate.autorig.deterministic.controls.SkinProfile)";
    inline static constexpr char unqualifiedArgument[] = "(SkinProfile)";
    inline static constexpr char qualifiedElement[] = "nijigenerate.autorig.deterministic.controls.SkinProfile";
    inline static constexpr char unqualifiedElement[] = "SkinProfile";
};
}
