#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>

namespace nicxlive::core { class Puppet; }
namespace nijigenerate::ext {

// Rest-space support of a projected joint on the adjoining surface.
struct JointFalloff {
    double x{}, y{}, dx{}, dy{}, length{}, shoulderLine{};

    template<class Point>
    JointFalloff(Point base, Point end, Point left, Point right) : x(base.x), y(base.y) {
        length=std::hypot(end.x-x,end.y-y);
        if (length<=1.e-6) return;
        dx=(end.x-x)/length;
        dy=(end.y-y)/length;
        const auto station=[&](Point p) { return (p.x-x)*dx+(p.y-y)*dy; };
        shoulderLine=std::clamp(std::min(station(left),station(right)),0.,length);
    }
    template<class Point>
    double weight(double px, double py, Point socket) const {
        // The pivot lies inside the neck. Blending its translation more
        // strongly on the midline than at the sides inverts the front arc.
        // Transfer a whole cross-section from the socket to the shoulder line.
        const double top=std::min(0.,(socket.x-x)*dx+(socket.y-y)*dy);
        if (length<=1.e-6 || shoulderLine-top<=1.e-6) return 0.;
        const auto station=(px-x)*dx+(py-y)*dy;
        const auto t=std::clamp((station-top)/(shoulderLine-top),0.,1.);
        return 1.-t*t*(3.-2.*t);
    }
};

struct JointAttachment {
    std::uint32_t rig, joint, origin;
};
void ngBindJointAttachment(const std::shared_ptr<nicxlive::core::Puppet>& puppet, const JointAttachment& attachment);
void ngRestoreJointAttachment(const std::shared_ptr<nicxlive::core::Puppet>& puppet);

} // namespace nijigenerate::ext
