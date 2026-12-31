#include "controls_displacement.hpp"
#include "controls_mouth_limits.hpp"
#include <cmath>
#include <algorithm>

namespace nijigenerate::autorig::deterministic::controls_detail {

contracts::Point2 localBendDisplacement(contracts::Point2 point, double x, double y,
    const Frame& localFrame) {
    const double curvature = x * .55 / localFrame.width;
    contracts::Point2 bent = point;
    if (std::abs(curvature) > 1e-12) {
        bent[0] = (1 / curvature - point[1]) * std::sin(point[0] * curvature);
        bent[1] = 1 / curvature - (1 / curvature - point[1]) * std::cos(point[0] * curvature);
    }
    return {bent[0] - point[0], bent[1] - point[1] + y * .1 * point[0]};
}

contracts::Point2 irisDisplacement(double x, double y, const Frame& eye, double height) {
    return {x * eye.width * .18, y * height * .18};
}

contracts::Point2 eyebrowDisplacement(contracts::Point2 point, double x, double y, const Frame& eye) {
    return {0., x * eye.width * .08 + y * point[0] * .15};
}

contracts::Point2 mouthDisplacement(contracts::Point2 point, double x, double expression,
    const Frame& mouthFrame, double height) {
    // A single painted mouth or an unsplit rim must still produce a
    // visible stroke at closure, even on small source textures.
    const double band=std::min(height,std::max(1.5,.045*mouthFrame.width));
    const double change=x<0. ? x*(height-band) : x*mouthFrame.width*2.*mouthOpeningTravel;
    const double t=std::clamp(2.*point[0]/mouthFrame.width,-1.,1.);
    return {0.,change*point[1]/height + expression*mouthFrame.width*mouthExpressionTravel*(1.-t*t)};
}

} // namespace nijigenerate::autorig::deterministic::controls_detail
