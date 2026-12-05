#pragma once
#include "head_surface_fit.hpp"
#include <numbers>

namespace nijigenerate::autorig::deterministic::head_surface {

// Sample the outer intersection of a ray with all projected mesh edges.
// Interior edges cannot extend past the silhouette; concave jaw sections
// are retained. Angles wrap at the seam.
struct RadialOutline {
    static constexpr int count=360;
    static constexpr double step=2.*std::numbers::pi/count;
    Point2 center;
    std::array<double,count> radius{};

    void segment(Point2 a,Point2 b) {
        for (int i=0;i<2;++i) { a[i]-=center[i]; b[i]-=center[i]; }
        double start=std::atan2(a[1],a[0]), end=std::atan2(b[1],b[0]);
        double span=std::remainder(end-start,2.*std::numbers::pi);
        if (span<0.) { start=end; span=-span; }
        const Point2 edge{b[0]-a[0],b[1]-a[1]};
        const double cross=a[0]*edge[1]-a[1]*edge[0];
        for (int i=int(std::ceil(start/step-1e-9)); i<=int(std::floor((start+span)/step+1e-9)); ++i) {
            const double denom=std::cos(i*step)*edge[1]-std::sin(i*step)*edge[0];
            if (std::abs(denom)<1e-10) continue;
            auto& r=radius[(i%count+count)%count];
            r=std::max(r,cross/denom);
        }
    }

    bool complete() const {
        return std::ranges::all_of(radius,[](double r){return std::isfinite(r) && r>1e-6;});
    }

    double at(double angle) const {
        const double index=angle/step+count;
        const int i=static_cast<int>(std::floor(index));
        return std::lerp(radius[i%count],radius[(i+1)%count],index-i);
    }
};

inline RadialOutline meshOutline(const std::vector<Point2>& mesh,Point2 center) {
    RadialOutline result{center};
    for (std::size_t r=0;r<rowCount;++r) for (std::size_t c=0;c<reference::columns;++c) {
        const auto a=r*reference::columns+c,b=r*reference::columns+(c+1)%reference::columns;
        result.segment(mesh[a],mesh[b]);
        if (r+1<rowCount) {
            result.segment(mesh[a],mesh[a+reference::columns]);
            result.segment(mesh[a],mesh[b+reference::columns]);
        }
    }
    return result;
}

// No point on the hidden scalp can enlarge the painted forehead. Include
// interior chart edges as they can become the silhouette at oblique views.
inline RadialOutline facialChartOutline(const std::vector<Point2>& mesh,Point2 center) {
    RadialOutline result{center};
    visitTriangles([&](const Triangle& triangle) {
        if (!triangle.skin) return;
        const auto [a,b,c]=triangle.vertices;
        result.segment(mesh[a],mesh[b]);
        result.segment(mesh[b],mesh[c]);
        result.segment(mesh[c],mesh[a]);
    });
    return result;
}

inline RadialOutline paintedOutline(const std::vector<Point2>& rim,Point2 center) {
    RadialOutline result{center};
    for (std::size_t i=0;i<rim.size();++i) result.segment(rim[i],rim[(i+1)%rim.size()]);
    return result;
}
}
