#pragma once

#include "../../fit3d/fit.hpp"
#include <algorithm>
#include <cmath>
#include <optional>
#include <map>
#include <vector>
#include <span>
#include <tuple>

namespace nijigenerate::autorig::deterministic::native_detail::outline {

using fit3d::XY;

// Welding may have inserted vertices after the front chart was sampled.
// Reattach by rest coordinates. Extend the nearest measured depths through
// the transparent margin, without falling back to a rear triangle.
inline std::vector<fit3d::XYZ> frontSamples(std::span<const XY> rest,std::span<const double> chart) {
    if (chart.size()<3 || chart.size()%3!=0) return {};
    std::vector<fit3d::XYZ> result;
    result.reserve(rest.size());
    std::vector<std::pair<double,double>> nearest;
    nearest.reserve(chart.size()/3);
    for (const auto& p : rest) {
        nearest.clear();
        for (std::size_t i=0;i<chart.size();i+=3) {
            const auto dx=p[0]-chart[i],dy=p[1]-chart[i+1];
            const auto d=dx*dx+dy*dy;
            if (d<1.e-8) {
                nearest.assign(1,{1.,chart[i+2]});
                break;
            }
            nearest.emplace_back(d,chart[i+2]);
        }
        const auto count=std::min<std::size_t>(4,nearest.size());
        std::partial_sort(nearest.begin(),nearest.begin()+count,nearest.end());
        double depth=0.,weight=0.;
        for (std::size_t i=0;i<count;++i) {
            const auto w=1./nearest[i].first;
            depth+=w*nearest[i].second;
            weight+=w;
        }
        result.push_back({p[0],p[1],depth/weight});
    }
    return result;
}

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

// Trace the material at a horizontal cut, starting on the visible sheet.
// Two crossings are adjacent only when they belong to the same mesh edge.
// Equal screen coordinates on different sheets never establish a connection.
class SideCuts {
    using XYZ=fit3d::XYZ;
    using Edge=std::array<std::uint32_t,2>;
    struct Link {
        Edge end;
        XYZ witness;
        bool lateral;
    };
    struct Crossing {
        XYZ point{};
        std::vector<Link> links;
    };
    std::vector<XYZ> points;
    std::span<const fit3d::Triangle> faces;
    static constexpr int bins=64;
    std::array<std::vector<std::size_t>,bins> rows;
    double top{},height{};
    int bin(double y) const {
        return std::clamp(int((y-top)*bins/height),0,bins-1);
    }

public:
    std::span<const XYZ> vertices() const { return points; }
    std::span<const fit3d::Triangle> triangles() const { return faces; }

    SideCuts(std::vector<XYZ> vertices,std::span<const fit3d::Triangle> triangles)
        : points(std::move(vertices)),faces(triangles) {
        if (points.empty()) return;
        const auto [a,b]=std::ranges::minmax_element(points,{},[](XYZ p){return p[1];});
        top=(*a)[1];
        height=(*b)[1]-top;
        if (!(height>0.)) return;
        for (std::size_t i=0;i<faces.size();++i) {
            const auto& t=faces[i];
            const auto lo=std::min({points[t[0]][1],points[t[1]][1],points[t[2]][1]});
            const auto hi=std::max({points[t[0]][1],points[t[1]][1],points[t[2]][1]});
            for (auto j=bin(lo);j<=bin(hi);++j) rows[j].push_back(i);
        }
    }

    // The first triple is the incoming front triangle. Subsequent triples
    // follow its far-side neighbours, truncated at a fold or an opening.
    std::vector<XYZ> trace(XY edge,double sign,double tolerance) const {
        if (!(height>0.) || !sign || edge[1]<top || edge[1]>=top+height) return {};
        // Use a consistent open end at a vertex lying exactly on the cut.
        const auto y=edge[1]+height*1.e-8;
        std::map<Edge,Crossing> cut;
        // A sheet may occupy several disjoint intervals at the same height.
        // Keep projected coverage separate from the mesh links used to trace the side.
        struct Interval {
            double inner;
            Edge outer;
        };
        std::vector<Interval> spans;
        const auto outward=[&](const Edge& e) {
            const auto& p=cut.at(e).point;
            return std::pair{sign*p[0],p[2]};
        };
        for (const auto index : rows[bin(y)]) {
            const auto& t=faces[index];
            Edge ends[2];
            unsigned count=0;
            for (unsigned j=0;j<3;++j) {
                auto a=t[j],b=t[(j+1)%3];
                if ((points[a][1]>y)==(points[b][1]>y)) continue;
                if (a>b) std::swap(a,b);
                const auto u=(y-points[a][1])/(points[b][1]-points[a][1]);
                ends[count++]={a,b};
                cut[Edge{a,b}].point={std::lerp(points[a][0],points[b][0],u),y,
                    std::lerp(points[a][2],points[b][2],u)};
            }
            if (count!=2) continue;
            if (outward(ends[1])<outward(ends[0])) std::swap(ends[0],ends[1]);
            spans.push_back({outward(ends[0]).first,ends[1]});
            const auto a=points[t[0]],b=points[t[1]],c=points[t[2]];
            const auto nx=(b[1]-a[1])*(c[2]-a[2])-(b[2]-a[2])*(c[1]-a[1]);
            const auto ny=(b[2]-a[2])*(c[0]-a[0])-(b[0]-a[0])*(c[2]-a[2]);
            const auto witness=*std::ranges::max_element(t,{},[&](auto v){return points[v][1];});
            // A hem cap can connect the outer cloth to its lining. Do not
            // follow such a downward/upward-facing edge into the interior.
            const bool lateral=std::abs(nx)>std::abs(ny);
            for (unsigned j=0;j<2;++j)
                cut.at(ends[j]).links.push_back({ends[1-j],points[witness],lateral});
        }
        // Merge overlapping intervals before matching the painted edge. An interior
        // seam is not a silhouette, and a separate panel must not hide a local rim.
        std::ranges::sort(spans,{},&Interval::inner);
        std::optional<Edge> start;
        double best=tolerance;
        for (std::size_t i=0;i<spans.size();) {
            auto outer=spans[i++].outer;
            while (i<spans.size() && spans[i].inner<=outward(outer).first) {
                if (outward(spans[i].outer)>outward(outer)) outer=spans[i].outer;
                ++i;
            }
            const auto gap=std::abs(edge[0]-cut.at(outer).point[0]);
            if (gap<=best) {
                start=outer;
                best=gap;
            }
        }
        if (!start) return {};
        const auto& rim=cut.at(*start);
        if (rim.links.size()!=2) return {};
        auto near=rim.links[0],far=rim.links[1];
        const auto slope=[&](const Link& link) {
            const auto& p=cut.at(link.end).point;
            return (p[2]-rim.point[2])/std::max(1.e-12,std::abs(p[0]-rim.point[0]));
        };
        if (slope(near)<slope(far)) std::swap(near,far);
        if (slope(near)<=slope(far) || !near.lateral) return {};
        std::vector<XYZ> path{cut.at(near.end).point,rim.point,near.witness};
        auto from=*start;
        while (far.lateral && far.end!=*start && path.size()/3<=cut.size()) {
            const auto& next=cut.at(far.end);
            const auto& current=cut.at(from).point;
            if (sign*(next.point[0]-current[0])>1.e-8 || next.point[2]>=current[2]) break;
            path.insert(path.end(),{current,next.point,far.witness});
            if (next.links.size()!=2) break;
            const auto link=next.links[next.links[0].end==from ? 1 : 0];
            from=far.end;
            far=link;
        }
        if (path.size()<6) return {};
        return path;
    }
};

struct Section {
    XY edge,normal;
    double radius;
    std::size_t firstSample{},sampleEnd{};
    std::optional<std::array<std::size_t,3>> triangle;
    std::array<double,3> weights{};
    std::size_t sheet{};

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

// Evaluate only the connected, newly front-facing strip up to the first
// apparent contour. Every witness is on the positive Y side of the cut.
inline double exposure(std::span<const XY> path,double sign,XY inherited,double pixel) {
    if (path.size()<6 || path.size()%3 || !sign || !(pixel>0.)) return 0.;
    const auto facing=[&](std::size_t i) {
        const auto a=path[i],b=path[i+1],w=path[i+2];
        return sign*((b[0]-a[0])*(w[1]-a[1])-(b[1]-a[1])*(w[0]-a[0]))>0.;
    };
    if (!facing(0)) return 0.;
    const double start=sign*path[1][0];
    double end=start;
    for (std::size_t j=3;j<path.size();j+=3) {
        const auto x=sign*path[j+1][0];
        if (!facing(j) || x<=end) break;
        end=x;
    }
    // Only the part of the newly visible strip not already covered by the grid
    // can extend the artwork. A gap behind its front edge belongs to the grid.
    const auto visible=std::min(1.,(end-start)/pixel);
    return visible*std::max(0.,end-std::max(start,sign*inherited[0]));
}

struct Motion {
    XY edge;
    double delta,radius,spacing;
    std::size_t sheet;
};

struct Rim {
    std::vector<Motion> samples;
    void merge(const Rim& other) {
        samples.insert(samples.end(),other.samples.begin(),other.samples.end());
    }
    XY offset(XY point,std::span<const std::size_t> sheets) const {
        double sum=0.,weight=0.;
        for (const auto& s : samples) {
            if (std::ranges::find(sheets,s.sheet)==sheets.end()) continue;
            const auto dx=(point[0]-s.edge[0])/s.radius;
            const auto dy=(point[1]-s.edge[1])/(4.*s.spacing);
            if (std::abs(dx)>=1. || std::abs(dy)>=1.) continue;
            // Smooth along the side. Larger excursions recruit more of the
            // interior rather than shortening the exposed strip.
            const auto w=(1.-dy*dy)*(1.-dy*dy);
            const auto fade=1.-dx*dx;
            sum+=w*fade*fade*s.delta;
            weight+=w;
        }
        return {sum/std::max(1.,weight),0.};
    }
};

inline Rim project(std::span<const Section> sections,std::span<const XY> projected,double spacing,double pixel,
        std::span<const XY> rest,std::span<const XY> posed) {
    Rim result;
    for (const auto& s : sections) {
        const double sign=s.normal[0];
        if (!s.triangle || !sign || !(spacing>0.) || !(s.radius>0.) ||
            s.sampleEnd>projected.size() || s.firstSample>=s.sampleEnd || s.sampleEnd-s.firstSample<6) continue;
        const auto path=projected.subspan(s.firstSample,s.sampleEnd-s.firstSample);
        const auto point=s.inherited(rest,posed);
        if (std::abs(point[1]-path[1][1])>=s.radius) continue;
        const auto grow=exposure(path,sign,point,pixel);
        if (grow>0.)
            result.samples.push_back({s.edge,sign*grow,std::max(s.radius,2.*grow),spacing,s.sheet});
    }
    return result;
}

}
