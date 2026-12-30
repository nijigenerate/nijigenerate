#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>

namespace nicxlive::core { class Puppet; }
namespace nijigenerate::ext {

// Rest-space support of a projected joint on the adjoining surface.
struct JointFalloff {
    double x{}, y{}, dx{}, dy{}, length{}, radius{};

    template<class Point>
    JointFalloff(Point base, Point end, Point left, Point right) : x(base.x), y(base.y) {
        length=std::hypot(end.x-x,end.y-y);
        if (length<=1.e-6) return;
        dx=(end.x-x)/length;
        dy=(end.y-y)/length;
        const auto span=[&](Point p) { return std::abs((p.x-x)*dy-(p.y-y)*dx); };
        radius=std::min(span(left),span(right));
    }
    double weight(double px, double py) const {
        if (length<=1.e-6 || radius<=1.e-6) return 0.;
        const auto u=((px-x)*dy-(py-y)*dx)/radius;
        const auto v=std::max(0.,((px-x)*dx+(py-y)*dy)/length);
        const auto t=std::min(1.,std::hypot(u,v));
        return 1.-t*t*(3.-2.*t);
    }
};

struct JointAttachment {
    std::uint32_t rig, joint, origin;
};
void ngBindJointAttachment(const std::shared_ptr<nicxlive::core::Puppet>& puppet, const JointAttachment& attachment);
void ngRestoreJointAttachment(const std::shared_ptr<nicxlive::core::Puppet>& puppet);

} // namespace nijigenerate::ext
