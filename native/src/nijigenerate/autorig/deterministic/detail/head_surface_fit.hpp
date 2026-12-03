#pragma once

#include "head_surface_reference.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <span>
#include <vector>

namespace nijigenerate::autorig::deterministic::head_surface {
using contracts::Point2;
using contracts::Point3;
namespace reference = head_surface_reference;

inline Point3 mix(Point3 a, Point3 b, double t) {
    return {std::lerp(a[0], b[0], t), std::lerp(a[1], b[1], t), std::lerp(a[2], b[2], t)};
}

struct Frame {
    Point2 tangent{1., 0.};
    Point2 normal{0., 1.};

    Point2 local(Point2 world) const {
        return {tangent[0]*world[0]+tangent[1]*world[1],
            normal[0]*world[0]+normal[1]*world[1]};
    }

    Point3 model(Point3 local) const {
        return {tangent[0]*local[0]+normal[0]*local[1],
            tangent[1]*local[0]+normal[1]*local[1], local[2]};
    }
};

inline Frame alignedFrame(Point2 a, Point2 b) {
    if (a[0] > b[0]) std::swap(a, b);
    const auto length = std::hypot(b[0]-a[0], b[1]-a[1]);
    if (length < 1e-6) return {};
    const double x = (b[0]-a[0])/length, y = (b[1]-a[1])/length;
    return {{x,y},{-y,x}};
}

struct Row {
    double y;
    Point2 bounds;
};

inline Point2 sample(std::span<const Row> rows, double y) {
    if (y <= rows.front().y) return rows.front().bounds;
    if (y >= rows.back().y) return rows.back().bounds;
    auto end = std::ranges::upper_bound(rows, y, {}, &Row::y);
    const auto& a = *(end-1);
    return {std::lerp(a.bounds[0], end->bounds[0], (y-a.y)/(end->y-a.y)),
        std::lerp(a.bounds[1], end->bounds[1], (y-a.y)/(end->y-a.y))};
}

inline std::vector<Row> outlineRows(const compat::Slice<Point2>& outline, const Frame& frame, double pixel) {
    std::map<long, Row> bins;
    const auto pitch=std::max(2.5*pixel,1e-7);
    for (const auto world : outline) {
        const auto p = frame.local(world);
        auto [it, inserted] = bins.try_emplace(std::lround(p[1]/pitch), Row{p[1],{p[0],p[0]}});
        if (!inserted) {
            it->second.bounds[0] = std::min(it->second.bounds[0], p[0]);
            it->second.bounds[1] = std::max(it->second.bounds[1], p[0]);
        }
    }
    std::vector<Row> rows;
    for (const auto& [key, row] : bins) {
        if (row.bounds[1]-row.bounds[0] > 1e-7) rows.push_back(row);
    }
    return rows;
}

inline constexpr std::size_t rowCount = reference::packed.size()/(3*reference::columns);
struct Triangle {
    std::array<std::size_t,3> vertices;
    bool skin;
};

template<class Visit> void visitTriangles(Visit&& visit) {
    for (std::size_t row=0; row+1<rowCount; ++row) {
        for (std::size_t col=0; col<reference::columns; ++col) {
            const auto a=row*reference::columns+col;
            const auto b=row*reference::columns+(col+1)%reference::columns;
            const auto c=a+reference::columns, d=b+reference::columns;
            const bool skin=row>=reference::faceFirst && row<reference::faceLast &&
                col+1<reference::faceColumns;
            visit(Triangle{{a,b,d},skin});
            visit(Triangle{{a,d,c},skin});
        }
    }
}

// Sample the fixed facial surface along the front view's depth axis. Grid
// padding does not belong to the visible face; extend the closest rim depth
// there instead of sampling the back of the head.
struct EyePatch {
    Point2 center{}, horizontal{}, vertical{};
    std::array<double,6> coefficients{};

    Point2 coordinates(Point2 p) const {
        const double x=p[0]-center[0], y=p[1]-center[1];
        return {x*horizontal[0]+y*horizontal[1],x*vertical[0]+y*vertical[1]};
    }
    double weight(Point2 uv) const {
        const double t=std::clamp((1.85-std::hypot(uv[0],uv[1]))/.83,0.,1.);
        return t*t*t*(10.+t*(-15.+6.*t));
    }
    double depth(Point2 uv) const {
        const double u=uv[0],v=uv[1];
        const auto [a,b,c,d,e,f]=coefficients;
        return a+b*u+c*v+d*u*u+e*u*v+f*v*v;
    }
};

inline double frontDepthAt(std::span<const Point3> mesh, Point2 p, std::span<const EyePatch> eyes={}) {
    const auto fittedDepth=[&](Point2 position,double z) {
        for (const auto& eye : eyes) {
            const auto uv=eye.coordinates(position);
            const double w=eye.weight(uv);
            if (w>0.) z=std::lerp(z,eye.depth(uv),w);
        }
        return z;
    };
    double front = -std::numeric_limits<double>::infinity();
    visitTriangles([&](const Triangle& triangle) {
        if (!triangle.skin) return;
        const auto [ia, ib, ic] = triangle.vertices;
        const auto a = mesh[ia], b = mesh[ib], c = mesh[ic];
        const double ux=b[0]-a[0], uy=b[1]-a[1], vx=c[0]-a[0], vy=c[1]-a[1];
        const double det=ux*vy-uy*vx;
        if (std::abs(det)<1e-10) return;
        const double x=p[0]-a[0], y=p[1]-a[1];
        const double u=(x*vy-y*vx)/det, v=(ux*y-uy*x)/det;
        if (u>=-1e-8 && v>=-1e-8 && u+v<=1.+1e-8) {
            front=std::max(front,fittedDepth(p,a[2]+u*(b[2]-a[2])+v*(c[2]-a[2])));
        }
    });
    if (std::isfinite(front)) return front;

    double closest = std::numeric_limits<double>::infinity();
    const auto edge = [&](std::size_t ia, std::size_t ib) {
        const auto a=mesh[ia], b=mesh[ib];
        const double dx=b[0]-a[0], dy=b[1]-a[1];
        const double length=dx*dx+dy*dy;
        const double t=length>1e-10 ?
            std::clamp(((p[0]-a[0])*dx+(p[1]-a[1])*dy)/length,0.,1.) : 0.;
        const double x=p[0]-a[0]-t*dx, y=p[1]-a[1]-t*dy;
        const double distance=x*x+y*y;
        if (distance>=closest) return;
        closest=distance;
        front=fittedDepth({a[0]+t*dx,a[1]+t*dy},std::lerp(a[2],b[2],t));
    };
    constexpr auto first=reference::faceFirst*reference::columns;
    constexpr auto last=reference::faceLast*reference::columns;
    constexpr auto right=reference::faceColumns-1;
    for (std::size_t col=0; col<right; ++col) {
        edge(first+col,first+col+1);
        edge(last+col,last+col+1);
    }
    for (std::size_t row=first; row<last; row+=reference::columns) {
        edge(row,row+reference::columns);
        edge(row+right,row+reference::columns+right);
    }
    return front;
}

inline Point3 standardPoint(std::size_t row, std::size_t col) {
    const auto i = (row*reference::columns+col)*3;
    return {reference::packed[i]/16000., reference::packed[i+1]/16000., reference::packed[i+2]/16000.};
}

inline double ease(double t) {
    t = std::clamp(t, 0., 1.);
    return t*t*t*(10.+t*(-15.+6.*t));
}

struct Fit {
    std::vector<Point3> mesh;
    std::vector<EyePatch> eyes;
    std::vector<double> eyeBaseDepths;
    std::array<std::vector<Point3>,2> earLine;
    std::array<std::vector<Point3>,2> lowerEarLine;
    std::array<Point3,2> ear{}, jaw{}, upper{};
    Point3 chin{}, nape{};

    void translate(Point3 offset) {
        const auto move = [&](Point3& p) {
            for (std::size_t i=0; i<3; ++i) p[i]+=offset[i];
        };
        for (auto& p : mesh) move(p);
        for (auto& z : eyeBaseDepths) z+=offset[2];
        for (auto& eye : eyes) {
            eye.center[0]+=offset[0]; eye.center[1]+=offset[1];
            eye.coefficients[0]+=offset[2];
        }
        for (std::size_t i=0; i<2; ++i) {
            for (auto& p : earLine[i]) move(p);
            for (auto& p : lowerEarLine[i]) move(p);
            move(ear[i]);
            move(jaw[i]);
            move(upper[i]);
        }
        move(chin);
        move(nape);
    }
};

inline std::vector<Point3> depthSection(std::span<const Point3> mesh, double y, double z, int side,
    int direction=-1) {
    using Key = std::array<long long,2>;
    const auto key = [](Point3 p) {
        return Key{std::llround(1e5*p[0]), std::llround(1e5*p[1])};
    };
    struct Sample {
        Point3 point;
        std::vector<std::size_t> connections;
    };
    std::map<Key,std::size_t> index;
    std::vector<Sample> graph;
    const auto node = [&](Point3 p) {
        auto [it, inserted] = index.try_emplace(key(p), graph.size());
        if (inserted) graph.push_back({p,{}});
        return it->second;
    };
    std::optional<std::size_t> first, previous;
    Point3 contact{};
    double lateral = -std::numeric_limits<double>::infinity();
    visitTriangles([&](const Triangle& triangle) {
        std::array<Point3,2> hits;
        std::size_t count = 0;
        for (std::size_t i=0; i<3; ++i) {
            const auto a = mesh[triangle.vertices[i]], b = mesh[triangle.vertices[(i+1)%3]];
            if ((a[2]>z)==(b[2]>z)) continue;
            hits[count++] = mix(a,b,(z-a[2])/(b[2]-a[2]));
        }
        if (count!=2) return;
        if (hits[0][1]>hits[1][1]) std::swap(hits[0],hits[1]);
        const auto a=node(hits[0]), b=node(hits[1]);
        if (a==b) return;
        graph[a].connections.push_back(b);
        graph[b].connections.push_back(a);
        if (!(hits[0][1]<=y && y<hits[1][1])) return;
        const auto p = mix(hits[0],hits[1],(y-hits[0][1])/(hits[1][1]-hits[0][1]));
        if (side*p[0] > lateral) {
            lateral = side*p[0];
            contact = {p[0],y,z};
            first = direction<0 ? a : b;
            previous = direction<0 ? b : a;
        }
    });
    if (!first) return {};
    std::vector<Point3> result{contact};
    std::vector<bool> visited(graph.size());
    while (first && !visited[*first]) {
        const auto current = *first;
        visited[current] = true;
        auto p = graph[current].point;
        p[2] = z;
        if (std::hypot(p[0]-result.back()[0], p[1]-result.back()[1]) > 1e-5) result.push_back(p);
        first.reset();
        for (const auto next : graph[current].connections) {
            if (next==previous || visited[next] || direction*(graph[next].point[1]-p[1]) < -1e-6) continue;
            if (!first || direction*graph[next].point[1] > direction*graph[*first].point[1]) first = next;
        }
        previous = current;
    }
    return result;
}

struct FacialFeatures {
    std::optional<Point2> nose, mouth;
    double eyeSpacing = 0.;
    std::vector<std::array<double,4>> eyeBounds;
};

void fitFacialRelief(Fit& surface, const Frame& frame, const FacialFeatures& features, double mouth);

inline std::optional<Fit> fit(std::span<const Row> painted, const Frame& frame,
                              double eyeY, double chinDepth, const FacialFeatures& features = {}) {
    if (painted.size()<3) return {};
    const double top=painted.front().y, chin=painted.back().y, height=chin-top;
    double width=0.;
    for (const auto& r : painted) width=std::max(width,r.bounds[1]-r.bounds[0]);
    if (width<=1e-6 || height<=1e-6) return {};
    eyeY=std::clamp(eyeY,top+.20*height,chin-.20*height);
    std::array<Row,reference::faceLast-reference::faceFirst+1> source{};
    decltype(source) rimDepth;
    for (std::size_t r=0; r<source.size(); ++r) {
        const auto left=standardPoint(reference::faceFirst+r,0);
        const auto right=standardPoint(reference::faceFirst+r,reference::faceColumns-1);
        source[r]={left[1],{left[0],right[0]}};
        rimDepth[r]={left[1],{left[2],right[2]}};
    }
    // Fit facial heights in anatomical coordinates. Missing features inherit
    // their fraction of the observed interval between the eyes and chin.
    const auto belowEye = [&](double y) {
        return std::lerp(eyeY,chin,(y-reference::eyeY)/(1.-reference::eyeY));
    };
    const double gap=.025*height;
    const auto usable = [&](const std::optional<Point2>& point) {
        return point && (*point)[1]>eyeY+gap && (*point)[1]<chin-gap;
    };
    const double mouth=std::clamp(usable(features.mouth) ? (*features.mouth)[1] : belowEye(reference::mouthY),
        eyeY+2.*gap,chin-gap);
    const double nose=std::clamp(usable(features.nose) ? (*features.nose)[1] : belowEye(reference::noseY),
        eyeY+gap,mouth-gap);
    const std::array sourceY{0.,reference::eyeY,reference::noseY,reference::mouthY,1.};
    const std::array targetY{top,eyeY,nose,mouth,chin};
    std::array<double,4> slopes;
    std::array<double,5> derivatives;
    for (std::size_t i=0;i<slopes.size();++i)
        slopes[i]=(targetY[i+1]-targetY[i])/(sourceY[i+1]-sourceY[i]);
    derivatives.front()=slopes.front();
    derivatives.back()=slopes.back();
    for (std::size_t i=1;i+1<derivatives.size();++i)
        derivatives[i]=2.*slopes[i-1]*slopes[i]/(slopes[i-1]+slopes[i]);
    const auto mapY = [&](double y) {
        if (y<=0.) return top+y*derivatives.front();
        if (y>=1.) return chin+(y-1.)*derivatives.back();
        const auto i=static_cast<std::size_t>(std::ranges::upper_bound(sourceY,y)-sourceY.begin()-1);
        const double length=sourceY[i+1]-sourceY[i];
        const auto t=(y-sourceY[i])/length;
        return std::lerp(targetY[i],targetY[i+1],t*t*(3.-2.*t))+
            length*t*(1.-t)*((1.-t)*derivatives[i]-t*derivatives[i+1]);
    };
    const auto eyeBounds=sample(painted,eyeY);
    const auto refEyes=sample(source,reference::eyeY);
    const double refEyeU=reference::eyeSpacing/(refEyes[1]-refEyes[0]);
    const double eyeDelta=features.eyeSpacing>0. ?
        std::clamp(features.eyeSpacing/std::max(eyeBounds[1]-eyeBounds[0],1e-6)-refEyeU,-.16,.16) : 0.;
    const auto centerOffset = [&](const std::optional<Point2>& point) {
        if (!usable(point)) return 0.;
        const auto bounds=sample(painted,(*point)[1]);
        return std::clamp((*point)[0]-std::midpoint(bounds[0],bounds[1]),-.12*width,.12*width);
    };
    const double noseOffset=centerOffset(features.nose), mouthOffset=centerOffset(features.mouth);
    const auto map = [&](Point3 p) {
        const double y=mapY(p[1]);
        const auto from=sample(source,p[1]), to=sample(painted,y);
        const double sourceCenter=std::midpoint(from[0],from[1]);
        const double center=std::midpoint(to[0],to[1]);
        const double u=std::clamp((p[0]-from[0])/std::max(from[1]-from[0],1e-6),0.,1.);
        const double beyond=p[0]-std::lerp(from[0],from[1],u);
        const double lateral=2.*u-1., radius=std::abs(lateral);
        const double eyeWeight=1.-ease(std::abs(p[1]-reference::eyeY)/.16);
        const double socketWeight=radius<=refEyeU ? ease(radius/refEyeU) :
            ease((1.-radius)/(1.-refEyeU));
        const double eyeShift=.5*(to[1]-to[0])*eyeDelta*std::copysign(socketWeight,lateral)*eyeWeight;
        const double centerShift=(1.-ease(radius))*(noseOffset*(1.-ease(std::abs(p[1]-reference::noseY)/.12))+
            mouthOffset*(1.-ease(std::abs(p[1]-reference::mouthY)/.12)));
        const double faceX=std::lerp(to[0],to[1],u)+beyond*width+eyeShift+centerShift;

        // The frontal chart narrows to a point at the chin. Carry its observed
        // change around the rim, fading to a width-scaled cranium at depth.
        const auto rim=sample(rimDepth,p[1]);
        const double behind=std::lerp(rim[0],rim[1],u)-p[2];
        const double rear=ease(behind/.42);
        const double x=std::lerp(faceX,center+(p[0]-sourceCenter)*width,rear);
        // The neck defines the pivot. Its height must not pull the back of the jaw down.
        return Point3{x,std::lerp(y,top+p[1]*height,rear),chinDepth+width*p[2]};
    };
    Fit result;
    result.mesh.reserve(rowCount*reference::columns);
    for (std::size_t r=0;r<rowCount;++r)
        for (std::size_t c=0;c<reference::columns;++c) result.mesh.push_back(map(standardPoint(r,c)));
    fitFacialRelief(result,frame,features,mouth);
    // The reference already includes the bilateral cheek curvature; registration
    // transports that profile along with the drawn face and the neck.
    const std::array referenceE{reference::leftEar,reference::rightEar};
    const std::array referenceM{reference::leftJaw,reference::rightJaw};
    for (std::size_t i=0;i<2;++i) {
        const auto modelEar=map(referenceE[i]);
        auto line=depthSection(result.mesh,modelEar[1],modelEar[2],i==0 ? -1 : 1);
        auto lower=depthSection(result.mesh,modelEar[1],modelEar[2],i==0 ? -1 : 1,1);
        if (line.size()<3) return {};
        result.ear[i]=frame.model(line.front());
        for (auto& point : line) point=frame.model(point);
        for (auto& point : lower) point=frame.model(point);
        result.earLine[i]=std::move(line);
        result.lowerEarLine[i]=std::move(lower);
        result.jaw[i]=frame.model(map(referenceM[i]));
        const auto q=standardPoint(reference::faceFirst,i==0 ? 0 : reference::faceColumns-1);
        result.upper[i]=frame.model(map(q));
    }
    result.chin=frame.model(result.mesh[reference::faceLast*reference::columns+(reference::faceColumns-1)/2]);
    result.nape=frame.model(map(reference::nape));
    for (auto& point : result.mesh) point=frame.model(point);
    return result;
}
}
