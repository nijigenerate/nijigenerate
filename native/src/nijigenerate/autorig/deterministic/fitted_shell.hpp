#pragma once

#include "../fit3d/fit.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <span>

namespace nijigenerate::autorig::deterministic::native_detail::shell {

using fit3d::XY;
using Face = std::array<std::size_t,3>;

// A fitted garment and its inset detail can both refer to the same artwork.
// Keep the whole garment's rim intact. Adjacent pieces, equal masks and
// partially overlapping masks still contribute their own geometry.
struct OutlineMask {
    bool trunk{};
    bool detail{};
    std::set<std::uint32_t> parts;
};

inline void selectOutlineSurfaces(std::vector<std::size_t>& key,std::span<const OutlineMask> masks) {
    if (key.size()<2) return;
    const auto all=key;
    std::erase_if(key,[&](auto i) {
        const auto& inset=masks[i];
        return inset.detail && std::ranges::any_of(all,[&](auto k) {
            const auto& base=masks[k];
            return base.trunk && inset.parts.size()<base.parts.size() &&
                std::ranges::includes(base.parts,inset.parts);
        });
    });
}

struct Anchor {
    Face face;
    std::array<double,3> weights;

    XY point(std::span<const XY> mesh) const {
        XY p{};
        for (unsigned k=0;k<3;++k)
            for (unsigned a=0;a<2;++a) p[a]+=mesh[face[k]][a]*weights[k];
        return p;
    }
};

// Compare the whole painted sheet with its own skinned surface. Sampling both
// axes retains the waist and other concave sections missed by support planes.
struct Span {
    double low=std::numeric_limits<double>::infinity();
    double high=-std::numeric_limits<double>::infinity();

    void include(double x) { low=std::min(low,x); high=std::max(high,x); }
    bool valid() const { return high>=low; }
    double width() const { return high-low; }
    double edge(unsigned side) const { return side ? high : low; }
};

struct Profile {
    static constexpr int count=96;
    Span bounds[2],motion[2];
    // rows[axis] stores extents along axis, indexed along the other axis.
    std::array<Span,count> rows[2],front[2];

    double station(unsigned axis,double x) const {
        const auto& b=bounds[1-axis];
        return std::clamp((x-b.low)/std::max(b.width(),1.e-8),0.,1.)*(count-1);
    }

    // A second measurement is meaningful only for a fully sampled rim
    // matching the neutral sheet to within one profile interval on each axis.
    // A loose drawing's offset is intentional and must not be fitted away.
    bool matchesRim(const Profile& drawing) const {
        for (unsigned d=0;d<2;++d) {
            if (bounds[d].width()<=1.e-6) return false;
            double error=0.;
            for (int i=0;i<count;++i) {
                const auto& a=rows[d][i];
                const auto& b=drawing.rows[d][i];
                if (!a.valid() || !b.valid()) return false;
                error+=std::abs(a.low-b.low)+std::abs(a.high-b.high);
            }
            if (error/(2.*count)>bounds[d].width()/(count-1)) return false;
        }
        return true;
    }

    explicit Profile(std::span<const XY> points={},std::span<const fit3d::Triangle> faces={},
            std::span<const XY> origin={}) {
        if (origin.size()==points.size())
            for (std::size_t i=0;i<points.size();++i)
                for (unsigned d=0;d<2;++d) motion[d].include(points[i][d]-origin[i][d]);
        for (const auto p : points)
            for (unsigned d=0;d<2;++d) bounds[d].include(p[d]);
        for (unsigned d=0;d<2;++d) for (const auto p : points)
            rows[d][int(station(d,p[1-d])+.5)].include(p[d]);
        for (const auto& face : faces) {
            // In artwork coordinates Y points down. Keep the faces that were
            // front-facing in neutral, even as the closed volume turns.
            bool painted=false;
            if (origin.size()==points.size()) {
                const auto a=origin[face[0]],b=origin[face[1]],c=origin[face[2]];
                painted=(b[0]-a[0])*(c[1]-a[1])<(b[1]-a[1])*(c[0]-a[0]);
            }
            for (unsigned d=0;d<2;++d) for (unsigned k=0;k<3;++k) {
                const auto p=points[face[k]],q=points[face[(k+1)%3]];
                const auto a=station(d,p[1-d]),b=station(d,q[1-d]);
                if (painted) front[d][int(a+.5)].include(p[d]);
                if (a==b) continue;
                for (int j=int(std::ceil(std::min(a,b)));j<=std::max(a,b);++j) {
                    const auto x=std::lerp(p[d],q[d],(j-a)/(b-a));
                    rows[d][j].include(x);
                    if (painted) front[d][j].include(x);
                }
            }
        }
    }
};

// Preserve the original drawing's offset from the fitted template. Comparing
// changes also makes neutral an exact fixed point for a loose garment.
class Correction {
    static constexpr int count=Profile::count;
    struct Section { Span painted; XY residual{}; };
    std::array<Section,count> sections[2];
    Span bounds[2];
    XY ends[2]{};
public:
    Correction(const Profile& rest,const Profile& posed,const Profile& drawing,const Profile& inherited) {
        for (unsigned d=0;d<2;++d) {
            bounds[d]=inherited.bounds[d];
            for (unsigned side=0;side<2;++side)
                ends[d][side]=(posed.bounds[d].edge(side)-rest.bounds[d].edge(side))-
                    (inherited.bounds[d].edge(side)-drawing.bounds[d].edge(side));
            for (int j=0;j<count;++j) {
                auto& section=sections[d][j];
                section.painted=inherited.rows[d][j];
                if (!section.painted.valid()) continue;
                double weight=0.;
                // Suppress one-pixel boundary noise without bridging gaps in the drawing.
                for (int i=std::max(0,j-3);i<=std::min(count-1,j+3);++i) {
                    const auto& a=rest.rows[d][i]; const auto& b=posed.rows[d][i];
                    const auto& c=drawing.rows[d][i]; const auto& e=inherited.rows[d][i];
                    if (!a.valid() || !b.valid() || !c.valid() || !e.valid()) continue;
                    const auto w=double(4-std::abs(i-j));
                    for (unsigned side=0;side<2;++side)
                        section.residual[side]+=w*((b.edge(side)-a.edge(side))-(e.edge(side)-c.edge(side)));
                    weight+=w;
                }
                if (weight==0.) continue;
                const auto& cross=inherited.bounds[1-d];
                const auto position=cross.low+cross.width()*j/(count-1);
                const auto index=int(posed.station(d,position)+.5);
                const auto& front=posed.front[d][index];
                const auto& full=posed.rows[d][index];
                for (unsigned side=0;side<2;++side) {
                    auto& r=section.residual[side];
                    r/=weight;
                    if (!posed.motion[d].valid() || !inherited.motion[d].valid()) continue;
                    const auto material=std::clamp(r,posed.motion[d].low-inherited.motion[d].high,
                        posed.motion[d].high-inherited.motion[d].low);
                    // Vertex travel bounds material motion. The visible edge can
                    // advance farther only across newly exposed rear or side faces.
                    // Intersect that strip and the remaining outward displacement
                    // at the same screen coordinate, even for a loose garment.
                    const auto edge=section.painted.edge(side);
                    double extra=0.;
                    if (front.valid() && position>=posed.bounds[1-d].low && position<=posed.bounds[1-d].high) {
                        if (side)
                            extra=std::max(0.,std::min(edge+r,full.high)-std::max(edge+material,front.high));
                        else
                            extra=std::min(0.,std::max(edge+r,full.low)-std::min(edge+material,front.low));
                    }
                    r=material+extra;
                }
            }
        }
    }

    XY delta(XY point) const {
        XY result{};
        for (unsigned d=0;d<2;++d) {
            const auto& b=bounds[1-d];
            if (b.width()<=1.e-6 || bounds[d].width()<=1.e-6) continue;
            const auto t=std::clamp((point[1-d]-b.low)/b.width(),0.,1.)*(count-1);
            const auto j=int(t);
            const auto at=[&](int index) {
                const auto& s=sections[d][index];
                if (!s.painted.valid()) return 0.;
                double sum=0.,weight=0.;
                for (unsigned side=0;side<2;++side) {
                    const auto error=s.residual[side];
                    const auto band=std::max({bounds[d].width()*.06,s.painted.width()*.24,2.5*std::abs(error)});
                    const auto inside=(point[d]-s.painted.edge(side))*(side ? -1. : 1.);
                    const auto u=std::clamp(inside/band,0.,1.);
                    const auto w=(1.-u)*(1.-u)*(1.+2.*u);
                    sum+=w*error;
                    weight+=w;
                }
                return sum/std::max(1.,weight);
            };
            result[d]=std::lerp(at(j),at(std::min(count-1,j+1)),t-j);
            // At the very ends of the silhouette, a tangential slide can
            // change which section contains the extremum. Match that support
            // directly, without flattening the concave sections farther in.
            const auto side=unsigned(point[d]>(bounds[d].low+bounds[d].high)*.5);
            const auto distance=(bounds[d].edge(side)-point[d])*(side ? 1. : -1.);
            const auto span=bounds[d].width();
            const auto u=std::clamp(distance/(span*.12),0.,1.);
            const auto edge=ends[d][side];
            result[d]=std::lerp(edge,result[d],u*u*(3.-2.*u));
            const auto extra=std::max(0.,distance);
            if (side) result[d]=std::min(result[d],edge+extra);
            else result[d]=std::max(result[d],edge-extra);
        }
        return result;
    }
};

// Keep the displacement continuous across thin triangles and fade it to
// zero at welds. Bound differences, not absolute motion, so a translation
// of an entire sheet remains exact.
inline void constrain(std::span<const XY> inherited,std::span<const Face> faces,
        const std::vector<bool>& pinned,std::vector<XY>& mesh) {
    struct Edge { std::size_t a,b; double limit; };
    std::vector<Edge> edges;
    edges.reserve(faces.size()*3);
    for (const auto& f : faces) for (unsigned k=0;k<3;++k) {
        const auto a=f[k],b=f[(k+1)%3];
        if (pinned[a] && pinned[b]) continue;
        const auto u=inherited[a],v=inherited[b];
        edges.push_back({a,b,.38*std::hypot(u[0]-v[0],u[1]-v[1])});
    }
    for (int pass=0;pass<64;++pass) {
        bool changed=false;
        for (const auto& [a,b,limit] : edges) {
            const auto x=(mesh[a][0]-inherited[a][0])-(mesh[b][0]-inherited[b][0]);
            const auto y=(mesh[a][1]-inherited[a][1])-(mesh[b][1]-inherited[b][1]);
            const auto squared=x*x+y*y;
            if (squared<=limit*limit+1.e-10) continue;
            const auto gain=(1.-limit/std::sqrt(squared))*(pinned[a] || pinned[b] ? 1. : .5);
            if (!pinned[a]) { mesh[a][0]-=gain*x; mesh[a][1]-=gain*y; }
            if (!pinned[b]) { mesh[b][0]+=gain*x; mesh[b][1]+=gain*y; }
            changed=true;
        }
        if (!changed) break;
    }
}

// Positive areas at the four corners do not imply positive area during
// bilinear interpolation. Project a violated constraint back onto its keys,
// leaving neutral and all welded vertices fixed.
template<class Inherited>
inline void protectInterpolation(std::span<const XY> rest,std::span<const Face> faces,
        const std::vector<bool>& pinned,unsigned nx,unsigned ny,unsigned neutral,
        std::vector<std::vector<XY>>& keys,const Inherited& inherited) {
    if (nx<2 || ny<2) return;
    const auto area=[](XY a,XY b,XY c) {
        return (b[0]-a[0])*(c[1]-a[1])-(b[1]-a[1])*(c[0]-a[0]);
    };
    std::vector<bool> active(rest.size(),true),next(rest.size());
    std::vector<unsigned char> retries(rest.size());
    for (unsigned pass=0;;++pass) {
        std::fill(next.begin(),next.end(),false);
        bool changed=false;
        for (auto face : faces) {
            if (!active[face[0]] && !active[face[1]] && !active[face[2]]) continue;
            const auto original=area(rest[face[0]],rest[face[1]],rest[face[2]]);
            if (std::abs(original)<=1.e-6) continue;
            if (original<0.) std::swap(face[1],face[2]);
            // The editor samples the grid and stores the residual as floats.
            // A fraction of a nearly collinear triangle's area can be smaller
            // than the rounding error in one coordinate. Reserve a few ulps
            // of altitude, fading that margin out at the immutable rest key.
            double scaleBound=0.,edgeBound=0.;
            for (const auto& key : keys) for (unsigned i=0;i<3;++i) {
                const auto a=key[face[i]],b=key[face[(i+1)%3]];
                scaleBound=std::max({scaleBound,std::abs(a[0]),std::abs(a[1])});
                edgeBound=std::max(edgeBound,std::abs(a[0]-b[0])+std::abs(a[1]-b[1]));
            }
            const auto roundoff=8.*std::numeric_limits<float>::epsilon()*scaleBound*edgeBound;
            const auto constrain=[&](const std::array<unsigned,4>& index,double s,double t) {
                const double weight[]{(1.-s)*(1.-t),s*(1.-t),(1.-s)*t,s*t};
                XY p[3]{};
                for (unsigned j=0;j<4;++j) if (weight[j]>0.)
                    for (unsigned i=0;i<3;++i) for (unsigned d=0;d<2;++d)
                        p[i][d]+=weight[j]*keys[index[j]][face[i]][d];
                double movable=1.;
                for (unsigned j=0;j<4;++j) if (index[j]==neutral) movable-=weight[j];
                const auto minimum=std::max(.025*std::abs(original),roundoff*movable);
                const auto deficit=minimum-area(p[0],p[1],p[2]);
                if (deficit<=minimum*1.e-3) return;
                // At strongly pinned joins a positive minimum can be
                // infeasible. Back off only corrections introducing a new
                // reversal, keeping the same gain at every key of a vertex.
                if (pass>=24) {
                    if (deficit<minimum) return;
                    XY originalPose[3]{};
                    for (unsigned j=0;j<4;++j) if (weight[j]>0.)
                        for (unsigned i=0;i<3;++i) for (unsigned d=0;d<2;++d)
                            originalPose[i][d]+=weight[j]*inherited(index[j],face[i])[d];
                    if (area(originalPose[0],originalPose[1],originalPose[2])<=0.) return;
                    for (auto i : face) if (!pinned[i] && retries[i]<3 && !next[i]) {
                        const auto gain=++retries[i]==3 ? 0. : .5;
                        for (unsigned j=0;j<keys.size();++j) if (j!=neutral)
                            for (unsigned d=0;d<2;++d)
                                keys[j][i][d]=std::lerp(inherited(j,i)[d],keys[j][i][d],gain);
                        next[i]=true;
                        changed=true;
                    }
                    return;
                }
                XY grad[3]{};
                double scale=0.,total=0.;
                for (unsigned i=0;i<3;++i) if (!pinned[face[i]]) {
                    const auto a=p[(i+1)%3],b=p[(i+2)%3];
                    grad[i]={a[1]-b[1],b[0]-a[0]};
                    scale+=grad[i][0]*grad[i][0]+grad[i][1]*grad[i][1];
                }
                for (unsigned j=0;j<4;++j) if (index[j]!=neutral) total+=weight[j]*weight[j];
                if (scale*total<1.e-12) return;
                for (unsigned j=0;j<4;++j) if (index[j]!=neutral && weight[j]>0.)
                    for (unsigned i=0;i<3;++i) for (unsigned d=0;d<2;++d)
                        keys[index[j]][face[i]][d]+=grad[i][d]*(deficit*weight[j]/(scale*total));
                for (auto i : face) next[i]=true;
                changed=true;
            };
            for (unsigned x=0;x+1<nx;++x) for (unsigned y=0;y+1<ny;++y) {
                const auto base=x*ny+y;
                const std::array<unsigned,4> index{base,base+ny,base+1,base+ny+1};
                // The area is the weighted sum of cross(u_i,v_j) over the
                // four pairs of corner edges, with weights w_i*w_j. Pair
                // symmetric terms to bound the entire cell before sampling.
                XY u[4],v[4];
                for (unsigned j=0;j<4;++j) {
                    const auto& key=keys[index[j]];
                    for (unsigned d=0;d<2;++d) {
                        u[j][d]=key[face[1]][d]-key[face[0]][d];
                        v[j][d]=key[face[2]][d]-key[face[0]][d];
                    }
                }
                const auto bound=std::max(.025*std::abs(original),roundoff);
                bool safe=true;
                for (unsigned i=0;i<4 && safe;++i) for (unsigned j=0;j<=i;++j)
                    if (area({},u[i],v[j])+area({},u[j],v[i])<2.*bound) { safe=false; break; }
                if (safe) continue;
                constexpr unsigned steps=16;
                for (unsigned i=0;i<=steps;++i) for (unsigned j=0;j<=steps;++j)
                    constrain(index,double(i)/steps,double(j)/steps);
            }
        }
        if (!changed) break;
        active.swap(next);
    }
}

} // namespace nijigenerate::autorig::deterministic::native_detail::shell
