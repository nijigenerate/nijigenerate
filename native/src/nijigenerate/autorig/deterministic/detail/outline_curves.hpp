#pragma once

#include "../../fit3d/fit.hpp"
#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>
#include <map>
#include <span>
#include <tuple>

namespace nijigenerate::autorig::deterministic::native_detail::outline {

using fit3d::XY;

struct Pixel {
    XY position;
    bool hidden;
};

struct Knot {
    XY point, normal;
};

// Parametrize the two sides by height and the two hems by horizontal position.
// Take the envelope before masking. A hidden endpoint must not expose an
// interior cut. The stations are relative to the drawing, not the world origin.
inline std::vector<Knot> curves(std::span<const Pixel> pixels,double pixel,double spacing) {
    std::vector<Knot> result;
    if (pixels.empty() || !(pixel>0.) || !(spacing>0.)) return result;
    for (unsigned axis=0;axis<2;++axis) {
        const auto cross=1-axis;
        const auto [lo,hi]=std::ranges::minmax_element(pixels,{},[&](const Pixel& p) {
            return p.position[cross];
        });
        const auto start=lo->position[cross], span=hi->position[cross]-start;
        const auto steps=std::max(1L,std::lround(span/spacing));
        const auto lines=std::max(1L,std::lround(span/pixel));
        std::map<long,std::array<const Pixel*,2>> ends;
        for (const auto& p : pixels) {
            const auto line=span>0. ? std::lround((p.position[cross]-start)*lines/span) : 0L;
            auto& pair=ends[line];
            for (unsigned side=0;side<2;++side) {
                auto& current=pair[side];
                const auto key=[&](const Pixel& v) {
                    return std::tuple{side ? -v.position[axis] : v.position[axis],v.position[cross],!v.hidden};
                };
                if (!current || key(p)<key(*current)) current=&p;
            }
        }
        const auto first=result.size();
        for (long i=0;i<=steps;++i) {
            const auto station=double(i)*lines/steps;
            // Interpolate between adjacent scan lines, including exact half
            // pixels. Do not bridge a missing row or an occlusion boundary.
            const auto a=ends.find(long(std::floor(station))),b=ends.find(long(std::ceil(station)));
            if (a==ends.end() || b==ends.end()) continue;
            for (unsigned side=0;side<2;++side) {
                const auto& p=*a->second[side];
                const auto& q=*b->second[side];
                if (p.hidden || q.hidden || std::abs(p.position[axis]-q.position[axis])>spacing) continue;
                XY n{};
                n[axis]=side ? 1. : -1.;
                const auto t=station-a->first;
                result.push_back({{std::lerp(p.position[0],q.position[0],t),
                                   std::lerp(p.position[1],q.position[1],t)},n});
            }
        }
        // At the last row of an uneven hem both extrema can belong to
        // the same tip. Never propagate that isolated point across the
        // garment as the continuation of the opposite side.
        if (steps>1) {
            std::vector<bool> connected(result.size()-first);
            std::array<std::optional<std::size_t>,2> previous;
            for (auto i=first;i<result.size();++i) {
                const auto& p=result[i];
                auto& before=previous[p.normal[axis]>0.];
                if (before) {
                    const auto q=result[*before].point;
                    if (p.point[cross]-q[cross]<=1.5*spacing && std::abs(p.point[axis]-q[axis])<=2.*spacing)
                        connected[i-first]=connected[*before-first]=true;
                }
                before=i;
            }
            auto out=first;
            for (auto i=first;i<result.size();++i) if (connected[i-first]) result[out++]=result[i];
            result.resize(out);
        }
    }
    return result;
}

// A paired section has one degree of freedom. Lateral exposure must not
// change the hem height, even when the painted edge is a diagonal staircase.
struct Motion {
    XY edge;
    double delta,radius;
};

struct Field {
    std::vector<Motion> samples;
    double low=std::numeric_limits<double>::infinity(),high=-std::numeric_limits<double>::infinity();

    void include(double value) {
        low=std::min(low,value);
        high=std::max(high,value);
    }

    void append(XY edge,double sign,double radius,double grow) {
        grow=std::max(0.,grow);
        samples.push_back({edge,sign*grow,std::max(radius,2.*grow)});
    }

    void merge(const Field& other) {
        low=std::min(low,other.low);
        high=std::max(high,other.high);
        samples.insert(samples.end(),other.samples.begin(),other.samples.end());
    }

    double offset(XY point,double posed) const {
        double sum=0.,total=0.,coverage=0.,coverageWeight=0.;
        for (const auto& sample : samples) {
            const auto x=point[0]-sample.edge[0],y=point[1]-sample.edge[1];
            const auto taper=1.-(x*x+y*y)/(sample.radius*sample.radius);
            if (taper<=0.) continue;
            const auto weight=taper*taper*taper*taper;
            sum+=sample.delta*weight;
            total+=weight;
            coverageWeight+=weight*weight;
            coverage+=weight*weight*taper*taper;
        }
        if (!(coverageWeight>0.)) return 0.;
        // The falloff can carry a large offset from a neighboring section.
        // Never extend that vertex past the projected support of the sheet.
        const auto delta=(sum/total)*(coverage/coverageWeight);
        return std::clamp(delta,std::min(0.,low-posed),std::max(0.,high-posed));
    }
};

struct Rim {
    Field x,y;

    void merge(const Rim& other) {
        x.merge(other.x);
        y.merge(other.y);
    }

    XY offset(XY point,XY posed) const {
        return {x.offset(point,posed[0]),y.offset(point,posed[1])};
    }
};

// Pitch moves the upper and lower boundaries of the rear sheet. A side
// section may only extend where the projected sheet reaches its posed row.
class ProjectedRows {
    struct Row {
        double left=std::numeric_limits<double>::infinity(),right=-std::numeric_limits<double>::infinity();
        void include(double x) { left=std::min(left,x); right=std::max(right,x); }
        double support(double sign) const { return sign>0. ? right : -left; }
    };
    std::map<long,Row> rows;
    std::map<long,std::array<Row,2>> columns;
    double origin,left,step;
    double first=std::numeric_limits<double>::infinity(),last=-std::numeric_limits<double>::infinity();
public:
    ProjectedRows(std::span<const XY> pairs,double spacing,Rim& rim) : origin(0.),left(0.),step(spacing) {
        if (pairs.empty() || !(step>0.)) return;
        origin=pairs.front()[1];
        left=pairs.front()[0];
        for (const auto p : pairs) {
            origin=std::min(origin,p[1]);
            left=std::min(left,p[0]);
        }
        for (std::size_t i=0;i<pairs.size();++i) {
            const auto p=pairs[i];
            rim.x.include(p[0]);
            rim.y.include(p[1]);
            rows[std::lround((p[1]-origin)/step)].include(p[0]);
            columns[std::lround((p[0]-left)/step)][i%2].include(p[1]);
            if (i%2==0) {
                first=std::min(first,p[1]);
                last=std::max(last,p[1]);
            }
        }
    }

    double exposure(XY posed,double sign,double grow) const {
        if (grow<=0. || rows.empty()) return 0.;
        const auto outside=std::max({0.,first-posed[1],posed[1]-last});
        if (outside>=2.*step) return 0.;
        const auto t=(posed[1]-origin)/step;
        const auto b=rows.lower_bound(long(std::ceil(t)));
        const auto a=b==rows.begin() ? b : std::prev(b);
        const auto right=b==rows.end() ? a : b;
        if (right->first-a->first>2 && std::min(t-a->first,right->first-t)>1.) return 0.;
        const auto u=a==right ? 0. : std::clamp((t-a->first)/(right->first-a->first),0.,1.);
        const auto support=std::lerp(a->second.support(sign),right->second.support(sign),u);
        // Allow one sampling interval at the boundary of a quantized row.
        const auto gap=std::max(0.,support-sign*posed[0]+step);
        return std::min(grow,gap)*(1.-outside/(2.*step));
    }

    double revealed(XY point,double sign,double applied) const {
        const auto t=(point[0]-left)/step;
        const auto a=columns.find(long(std::floor(t))),b=columns.find(long(std::ceil(t)));
        if (a==columns.end() || b==columns.end()) return 0.;
        const auto at=[&](unsigned side) {
            const auto u=a->second[side].support(sign),v=b->second[side].support(sign);
            if (!std::isfinite(u) || !std::isfinite(v)) return -std::numeric_limits<double>::infinity();
            return std::lerp(u,v,t-a->first);
        };
        const auto back=at(0),front=at(1);
        if (!std::isfinite(back) || !std::isfinite(front)) return 0.;
        return std::max(0.,std::min(back-front-applied,back-sign*point[1]));
    }
};

struct Section {
    XY edge,normal;
    double radius;
    std::size_t firstSample{},sampleEnd{};
    std::optional<std::array<std::size_t,3>> triangle;
    std::array<double,3> weights{};

    XY inherited(std::span<const XY> rest,std::span<const XY> posed) const {
        XY point=edge;
        for (unsigned v=0;v<3;++v) {
            const auto vertex=(*triangle)[v];
            for (unsigned d=0;d<2;++d)
                point[d]+=(posed[vertex][d]-rest[vertex][d])*weights[v];
        }
        return point;
    }
};

// A turn can expose the back through a notch without any vertical motion
// of its material. Fit one fraction of the notch depth to the newly visible
// strip. Both slopes retain their proportions and the endpoints stay fixed.
struct HemPoint {
    std::size_t index;
    double x,height,exposed,depth{};
};

inline void coverNotches(std::span<HemPoint> curve,double sign,double spacing,Field& field) {
    while (!curve.empty()) {
        std::size_t end=1;
        while (end<curve.size() && curve[end].x-curve[end-1].x<=1.5*spacing) ++end;
        const auto run=curve.first(end);
        curve=curve.subspan(end);
        double peak=run.front().height;
        for (auto& p : run) {
            peak=std::max(peak,p.height);
            p.depth=peak-p.height;
        }
        peak=run.back().height;
        for (auto i=end;i>0;--i) {
            auto& p=run[i-1];
            peak=std::max(peak,p.height);
            p.depth=std::min(p.depth,peak-p.height);
        }
        for (std::size_t i=0;i<end;) {
            if (run[i].depth<=0.) { ++i; continue; }
            const auto start=i;
            double sum=0.,weight=0.;
            for (;i<end && run[i].depth>0.;++i) {
                const auto& p=run[i];
                sum+=p.depth*std::min(p.exposed,p.depth);
                weight+=p.depth*p.depth;
            }
            if (weight>0.) for (auto j=start;j<i;++j)
                field.samples[run[j].index].delta+=sign*run[j].depth*(sum/weight);
        }
    }
}

inline Rim project(std::span<const Section> sections,std::span<const XY> projected,double spacing,
        std::span<const XY> rest,std::span<const XY> posed) {
    Rim result;
    const ProjectedRows rows(projected,spacing,result);
    // Resolve the hem first. Each side then follows the height of its
    // corresponding point on the projected curve.
    for (const auto axis : {1u,0u}) for (const auto& s : sections) {
        const auto sign=s.normal[axis];
        if (!s.triangle || sign==0. || s.firstSample==s.sampleEnd) continue;
        double front=-std::numeric_limits<double>::infinity(),back=front;
        for (auto j=s.firstSample;j<s.sampleEnd;j+=2) {
            back=std::max(back,sign*projected[j][axis]);
            front=std::max(front,sign*projected[j+1][axis]);
        }
        if (axis==1) {
            result.y.append(s.edge,sign,s.radius,back-front);
            continue;
        }
        auto point=s.inherited(rest,posed);
        point[1]+=result.y.offset(s.edge,point[1]);
        result.x.append(s.edge,sign,s.radius,rows.exposure(point,sign,back-front));
    }
    std::array<std::vector<HemPoint>,2> hems;
    std::size_t index=0;
    for (const auto& s : sections) {
        const auto sign=s.normal[1];
        if (!s.triangle || sign==0. || s.firstSample==s.sampleEnd) continue;
        auto point=s.inherited(rest,posed);
        const auto delta=result.offset(s.edge,point);
        point[0]+=delta[0];
        point[1]+=delta[1];
        const auto exposed=rows.revealed(point,sign,std::max(0.,sign*delta[1]));
        hems[sign>0.].push_back({index++,s.edge[0],sign*s.edge[1],exposed});
    }
    coverNotches(hems[0],-1.,spacing,result.y);
    coverNotches(hems[1],1.,spacing,result.y);
    return result;
}

}
