#pragma once

#include "../fit3d/fit.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <queue>
#include <set>
#include <span>

namespace nijigenerate::autorig::deterministic::native_detail::shell {

using fit3d::XY;
using Face = std::array<std::size_t,3>;

// Continue a weld on the receiving mesh only. Measure reach along connected
// edges in the neutral pose so it cannot grow when a limb rotates farther.
class WeldTransition {
    struct Node {
        std::size_t index;
        double gain;
        bool boundary;
        std::vector<std::pair<std::size_t,double>> neighbors;
    };
    std::vector<Node> nodes;
    std::vector<std::size_t> anchors;
    double tolerance{};

public:
    WeldTransition()=default;

    WeldTransition(std::span<const XY> rest,std::span<const Face> faces,const std::vector<bool>& pinned,
            const std::vector<bool>& seam,double reach) {
        if (reach<=0.) return;
        tolerance=reach*1.e-8;
        const auto count=rest.size();
        std::vector<std::map<std::size_t,double>> weights(count);
        std::map<std::pair<std::size_t,std::size_t>,unsigned> incidence;
        for (const auto& face : faces) for (unsigned t=0;t<3;++t) {
            const auto i=face[t],j=face[(t+1)%3],k=face[(t+2)%3];
            ++incidence[std::minmax(i,j)];
            const XY a{rest[j][0]-rest[i][0],rest[j][1]-rest[i][1]};
            const XY b{rest[k][0]-rest[i][0],rest[k][1]-rest[i][1]};
            const auto x=std::hypot(a[0],a[1]),y=std::hypot(b[0],b[1]);
            const auto denom=x*y+a[0]*b[0]+a[1]*b[1];
            if (denom<=1.e-12) continue;
            // Mean value coordinates stay positive on obtuse triangles.
            const auto half=std::abs(a[0]*b[1]-a[1]*b[0])/denom;
            weights[i][j]+=half/x;
            weights[i][k]+=half/y;
        }
        std::vector<bool> boundary(count);
        for (const auto& [edge,n] : incidence) if (n==1)
            boundary[edge.first]=boundary[edge.second]=true;
        std::vector<double> distance(count,std::numeric_limits<double>::infinity());
        std::priority_queue<std::pair<double,std::size_t>> queue;
        for (std::size_t i=0;i<count;++i) if (seam[i] && pinned[i]) {
            distance[i]=0.;
            queue.emplace(0.,i);
            anchors.push_back(i);
        }
        while (!queue.empty()) {
            const auto [negative,i]=queue.top();
            queue.pop();
            if (-negative>distance[i] || distance[i]>=reach) continue;
            double total=0.,second=0.;
            for (const auto& [j,w] : weights[i]) {
                const auto length=std::hypot(rest[j][0]-rest[i][0],rest[j][1]-rest[i][1]);
                const auto next=distance[i]+length;
                if (!pinned[j] && next<distance[j] && next<reach) {
                    distance[j]=next;
                    queue.emplace(-next,j);
                }
                total+=w;
                second+=w*length*length;
            }
            if (pinned[i] || total<=0.) continue;
            // Screen the harmonic extension against the inherited surface.
            // Its weight approaches zero with zero slope at the outer edge.
            const auto gap=reach-distance[i];
            auto& node=nodes.emplace_back(Node{i,1./(1.+second/total/(gap*gap)),boundary[i],{}});
            for (const auto& [j,w] : weights[i]) node.neighbors.emplace_back(j,w/total);
        }
    }

    bool apply(std::span<const XY> free,std::vector<XY>& posed,bool displacementOnly=false) const {
        if (anchors.empty()) return false;
        std::vector<XY> delta(posed.size()),bias(posed.size());
        double gap=0.;
        for (const auto i : anchors) {
            for (unsigned d=0;d<2;++d) delta[i][d]=posed[i][d]-free[i][d];
            gap=std::max(gap,std::hypot(delta[i][0],delta[i][1]));
        }
        if (gap<=tolerance) return false;
        if (nodes.empty()) return displacementOnly;
        // Interior vertices interpolate positions. At the open rim, extend
        // displacements instead to preserve the artwork's outline.
        for (const auto& node : nodes) if (!displacementOnly && !node.boundary) {
            for (const auto& [j,w] : node.neighbors) for (unsigned d=0;d<2;++d)
                bias[node.index][d]+=w*(free[j][d]-free[node.index][d]);
        }
        // Mean value weights are positive but not symmetric. Over-relaxation
        // can diverge on thin folds. A unit Gauss-Seidel step retains the
        // row's contraction and bounds a free rim by its anchor motions.
        for (unsigned pass=0;pass<256;++pass) {
            double largest=0.;
            for (const auto& node : nodes) {
                auto value=bias[node.index];
                for (const auto& [j,w] : node.neighbors) for (unsigned d=0;d<2;++d)
                    value[d]+=w*delta[j][d];
                auto& current=delta[node.index];
                for (unsigned d=0;d<2;++d) {
                    const auto next=node.gain*value[d];
                    largest=std::max(largest,std::abs(next-current[d]));
                    current[d]=next;
                }
            }
            if (largest<tolerance) break;
        }
        for (const auto& node : nodes) for (unsigned d=0;d<2;++d)
            posed[node.index][d]=free[node.index][d]+delta[node.index][d];
        return true;
    }

    void mark(std::vector<bool>& affected) const {
        for (const auto i : anchors) affected[i]=true;
        for (const auto& node : nodes) affected[node.index]=true;
    }
};

struct WeldPose {
    std::span<const XY> free,joined,contour;
    std::span<const double> frontWeight{};

    // The front target is absolute in the rig frame. Subtract the portion
    // of the weld transition already replaced by that target. A seam pin
    // has zero weight and zero contour displacement.
    void applyContour(std::span<XY> points) const {
        for (std::size_t i=0;i<contour.size();++i) {
            const double weight=frontWeight.empty() ? 0. : frontWeight[i];
            for (unsigned d=0;d<2;++d)
                points[i][d]=std::lerp(points[i][d],joined[i][d],weight)+contour[i][d];
        }
    }
};

struct WeldRange {
    std::uint32_t driver{};
    double initial{},selected{},limit{};
    unsigned attempts{},before{},after{};
};

// Fit one radius per connected join across the entire parameter surface.
// Changing the radius per frame would introduce a new discontinuity.
struct WeldTransitions {
    std::vector<WeldTransition> patches;
    std::vector<WeldRange> ranges;
    std::vector<std::size_t> rim;
    WeldTransition extension;
    double rimReach{};

    bool apply(std::span<const XY> free,std::vector<XY>& posed) const {
        bool changed=false;
        std::vector<XY> targets;
        for (const auto i : rim) {
            targets.push_back(posed[i]);
            posed[i]=free[i];
        }
        for (const auto& patch : patches) changed|=patch.apply(free,posed);
        if (!rim.empty()) {
            // Only the difference from the solved overlap needs to be
            // continued along the outline. Retain the driver's exact pins.
            const auto base=posed;
            for (std::size_t k=0;k<rim.size();++k) posed[rim[k]]=targets[k];
            changed|=extension.apply(base,posed,true);
        }
        return changed;
    }

    void fit(std::span<const XY> rest,std::span<const Face> faces,const std::vector<bool>& fixed,
            const std::map<std::uint32_t,std::vector<bool>>& contacts,
            std::span<const WeldPose> poses,unsigned nx,unsigned ny,const std::vector<bool>& outline={}) {
        *this=WeldTransitions{};
        const auto dist=[&](std::size_t i,std::size_t j) {
            return std::hypot(rest[i][0]-rest[j][0],rest[i][1]-rest[j][1]);
        };
        // Use the actual overlap to measure the distance between shoulders.
        // Extending the top outline must not narrow the transition at the axilla.
        auto pinned=fixed;
        for (std::size_t i=0;i<outline.size();++i) if (outline[i]) {
            pinned[i]=false;
            rim.push_back(i);
            double closest=INFINITY;
            for (const auto& [driver,seam] : contacts)
                for (std::size_t j=0;j<rest.size();++j) if (seam[j]) closest=std::min(closest,dist(i,j));
            if (std::isfinite(closest)) rimReach=std::max(rimReach,closest);
        }
        if (!rim.empty()) extension=WeldTransition(rest,faces,fixed,outline,rimReach);
        for (const auto& [driver,seam] : contacts) {
            XY lo{INFINITY,INFINITY},hi{-INFINITY,-INFINITY};
            double separation=INFINITY,edge=0.;
            for (std::size_t i=0;i<rest.size();++i) if (seam[i]) {
                for (unsigned d=0;d<2;++d) {
                    lo[d]=std::min(lo[d],rest[i][d]);
                    hi[d]=std::max(hi[d],rest[i][d]);
                }
                for (const auto& [other,mask] : contacts) if (other!=driver)
                    for (std::size_t j=0;j<rest.size();++j) if (mask[j])
                        separation=std::min(separation,dist(i,j));
            }
            for (const auto& face : faces) for (unsigned t=0;t<3;++t) {
                const auto i=face[t],j=face[(t+1)%3];
                if (seam[i]!=seam[j]) edge=std::max(edge,dist(i,j));
            }
            if (edge<=0. || separation<=0.) continue;
            // Two edge rings are needed for a transition. Stop at the
            // midpoint to the opposite contact or one extra contact span.
            const auto span=std::max(2.*edge,std::hypot(hi[0]-lo[0],hi[1]-lo[1]));
            const auto limit=std::min(2.*span,.5*separation);
            const auto start=std::min(span,limit);
            const auto& outer=patches.emplace_back(rest,faces,pinned,seam,limit);
            std::vector<bool> region(rest.size());
            outer.mark(region);
            std::vector<Face> local;
            for (auto f : faces) {
                const auto [i,j,k]=f;
                if ((!region[i] && !region[j] && !region[k]) || (pinned[i] && pinned[j] && pinned[k])) continue;
                const auto area=cross(rest[i],rest[j],rest[k]);
                if (std::abs(area)<=1.e-6) continue;
                if (area<0.) std::swap(f[1],f[2]);
                local.push_back(f);
            }
            auto& result=ranges.emplace_back(WeldRange{driver,start,start,limit});
            std::pair<unsigned,double> best{std::numeric_limits<unsigned>::max(),INFINITY};
            // Add a mesh ring at a time, bounding the number of trials on
            // dense contours. Keep a wider band only if it reduces folding.
            const auto step=std::max(edge,(limit-start)/8.);
            for (double reach=start;;reach=std::min(limit,reach+step)) {
                WeldTransition candidate(rest,faces,pinned,seam,reach);
                const auto score=measure(candidate,local,poses,nx,ny);
                if (!result.attempts++) result.before=score.first;
                if (score<best) {
                    best=score;
                    result.selected=reach;
                    result.after=score.first;
                    patches.back()=std::move(candidate);
                }
                if (!best.first || reach>=limit) break;
            }
        }
    }

private:
    static double cross(XY a,XY b,XY c) {
        return (b[0]-a[0])*(c[1]-a[1])-(b[1]-a[1])*(c[0]-a[0]);
    }

    // Compare exactly the same faces for each trial, before area repair.
    // Include all authored keys, edge midpoints and cell centres.
    static std::pair<unsigned,double> measure(const WeldTransition& patch,std::span<const Face> faces,
            std::span<const WeldPose> poses,unsigned nx,unsigned ny) {
        std::vector<std::vector<XY>> keys;
        for (const auto& pose : poses) {
            auto& q=keys.emplace_back(pose.joined.begin(),pose.joined.end());
            if (!pose.free.empty()) patch.apply(pose.free,q);
            pose.applyContour(q);
        }
        unsigned count=0;
        double inverted=0.;
        for (unsigned x=0;x+1<2*nx;++x) for (unsigned y=0;y+1<2*ny;++y) {
            const auto a=(x/2)*ny+y/2,b=a+(x%2)*ny,c=a+y%2,d=b+y%2;
            const auto point=[&](std::size_t i) {
                XY p{};
                for (unsigned axis=0;axis<2;++axis)
                    p[axis]=.25*(keys[a][i][axis]+keys[b][i][axis]+keys[c][i][axis]+keys[d][i][axis]);
                return p;
            };
            for (const auto& f : faces) {
                const auto area=cross(point(f[0]),point(f[1]),point(f[2]));
                if (area<=0.) {
                    ++count;
                    inverted-=area;
                }
            }
        }
        return {count,inverted};
    }
};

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

// Build support only from the painted front and its continuous exposed
// sides. A back-facing triangle, fold, open boundary or cap ends the strip.
// Never include unreferenced back vertices in the profile's bounds.
class FrontSections {
    using Triangle=fit3d::Triangle;
    std::vector<Triangle> faces;
    std::vector<bool> front,lateral;
    std::vector<std::vector<std::size_t>> adjacent;
    std::vector<XY> origin;
public:
    FrontSections(std::span<const fit3d::XYZ> rest,std::vector<Triangle> triangles)
        : faces(std::move(triangles)),adjacent(faces.size()) {
        for (const auto p : rest) origin.push_back({p[0],p[1]});
        std::map<std::pair<unsigned,unsigned>,std::size_t> edges;
        for (std::size_t i=0;i<faces.size();++i) {
            const auto& f=faces[i];
            const auto a=rest[f[0]],b=rest[f[1]],c=rest[f[2]];
            const auto nx=(b[1]-a[1])*(c[2]-a[2])-(b[2]-a[2])*(c[1]-a[1]);
            const auto ny=(b[2]-a[2])*(c[0]-a[0])-(b[0]-a[0])*(c[2]-a[2]);
            lateral.push_back(std::abs(nx)>std::abs(ny));
            front.push_back((b[0]-a[0])*(c[1]-a[1])<(b[1]-a[1])*(c[0]-a[0]));
            for (unsigned k=0;k<3;++k) {
                const auto [it,inserted]=edges.try_emplace(std::minmax(f[k],f[(k+1)%3]),i);
                if (!inserted) {
                    adjacent[i].push_back(it->second);
                    adjacent[it->second].push_back(i);
                }
            }
        }
    }

    Profile profile(std::span<const XY> posed={}) const {
        if (posed.empty()) posed=origin;
        std::vector<std::size_t> queue;
        std::vector<bool> pending(faces.size());
        for (std::size_t i=0;i<faces.size();++i) {
            const auto& f=faces[i];
            const auto a=posed[f[0]],b=posed[f[1]],c=posed[f[2]];
            if ((b[0]-a[0])*(c[1]-a[1])>=(b[1]-a[1])*(c[0]-a[0])) continue;
            if (front[i]) queue.push_back(i);
            else pending[i]=lateral[i];
        }
        std::vector<Triangle> selected;
        std::vector<XY> points,rest;
        std::vector<unsigned> remap(origin.size(),~0u);
        for (std::size_t j=0;j<queue.size();++j) {
            const auto i=queue[j];
            for (auto k : adjacent[i]) if (pending[k]) {
                pending[k]=false;
                queue.push_back(k);
            }
            auto f=faces[i];
            for (auto& v : f) {
                if (remap[v]==~0u) {
                    remap[v]=unsigned(points.size());
                    points.push_back(posed[v]);
                    rest.push_back(origin[v]);
                }
                v=remap[v];
            }
            selected.push_back(f);
        }
        return Profile(points,selected,rest);
    }
};

// Sample both profiles at the drawing's stations. The trunk can extend
// below the painted Part, so normalizing by the whole template would pair
// the bottom of the artwork with the hip instead of the waist.
inline Profile atDrawingRows(const Profile& volume,const Profile& art) {
    Profile result;
    result.bounds[1]=art.bounds[1];
    result.motion[0]=volume.motion[0];
    for (int i=0;i<Profile::count;++i) {
        const auto y=art.bounds[1].low+art.bounds[1].width()*i/(Profile::count-1);
        if (y<volume.bounds[1].low || y>volume.bounds[1].high) continue;
        const auto j=int(volume.station(0,y)+.5);
        const auto row=volume.rows[0][j];
        if (!row.valid()) continue;
        result.rows[0][i]=row;
        result.front[0][i]=volume.front[0][j];
        result.bounds[0].include(row.low);
        result.bounds[0].include(row.high);
    }
    return result;
}

inline void fitOutlineRows(const Profile& rest,const Profile& posed,std::span<const XY> drawing,
        std::span<const XY> inherited,std::span<const Face> faces,const std::vector<bool>& pinned,
        std::vector<XY>& mesh,std::span<const XY> front={}) {
    if (drawing.empty() || drawing.size()!=inherited.size()) return;
    const Profile paint(drawing),current(inherited,{},drawing);
    const auto base=atDrawingRows(rest,paint),target=atDrawingRows(posed,current);
    if (!base.bounds[0].valid() || !target.bounds[0].valid()) return;
    const Correction correction(base,target,paint,current);
    const auto before=mesh;
    for (std::size_t i=0;i<mesh.size();++i) if (!pinned[i]) {
        const auto p=mesh[i];
        if (p[1]<current.bounds[1].low || p[1]>current.bounds[1].high) continue;
        const auto row=int(current.station(0,p[1])+.5);
        const auto& span=current.rows[0][row];
        if (!span.valid() || !target.rows[0][row].valid()) continue;
        auto dx=correction.delta(p)[0];
        if (!front.empty()) {
            // A second measurement can only continue a side that already
            // extends beyond the projected front. Never pull it back through
            // the front or accumulate a correction on the receding edge.
            const auto outward=p[0]-.5*(span.low+span.high);
            if (dx*outward<=0. || (p[0]-front[i][0])*outward<=0.) continue;
            const unsigned side=outward>0.;
            const auto gap=target.rows[0][row].edge(side)-span.edge(side);
            if (gap*outward<=0.) continue;
            dx=std::copysign(std::min(std::abs(gap),std::abs(dx)),dx);
        }
        mesh[i][0]+=dx;
    }
    constrain(before,faces,pinned,mesh);
}

// Keep the neck-facing part of the welded sheet on its solved shoulder.
// The weld solver's search radius can reach well into the chest. Use the
// actual overlap in the rest skeleton's frame, not that search radius.
inline std::vector<bool> shoulderSupport(std::span<const XY> rest,std::span<const Face> faces,
        const std::map<std::uint32_t,std::vector<bool>>& contacts,XY origin,XY down,double length) {
    std::vector<bool> selected(rest.size());
    if (contacts.empty() || length<=1.e-6) return selected;
    const auto station=[&](std::size_t i) {
        return (rest[i][0]-origin[0])*down[0]+(rest[i][1]-origin[1])*down[1];
    };
    std::vector<std::size_t> queue;
    double end=-std::numeric_limits<double>::infinity();
    for (const auto& [driver,seam] : contacts) {
        for (std::size_t i=0;i<seam.size();++i) if (seam[i] && !selected[i]) {
            end=std::max(end,station(i));
            selected[i]=true;
            queue.push_back(i);
        }
    }
    end=std::min(end,length);
    std::vector<std::vector<std::size_t>> adjacent(rest.size());
    for (const auto& face : faces) for (unsigned k=0;k<3;++k) {
        const auto a=face[k],b=face[(k+1)%3];
        adjacent[a].push_back(b);
        adjacent[b].push_back(a);
    }
    for (std::size_t j=0;j<queue.size();++j) {
        for (auto i : adjacent[queue[j]]) if (!selected[i] && station(i)<=end) {
            selected[i]=true;
            queue.push_back(i);
        }
    }
    return selected;
}

// Start on the solved weld and advance free vertices towards the fitted
// front. Moving one corner A changes cross(B-A,C-B) linearly. On a bilinear
// key cell the area is biquadratic. Products of corner weights with the same
// summed indices share a Bernstein basis function, up to a positive factor.
// Budget only decreases of each coefficient, so clipping another key later
// cannot invalidate the move. Revisit neighbours as space becomes available.
inline void fitFreeFront(std::span<const XY> rest,std::span<const Face> faces,
        const std::vector<bool>& pinned,unsigned nx,unsigned ny,unsigned neutral,
        std::vector<std::vector<XY>>& keys,const std::vector<std::vector<XY>>& goal) {
    if (nx<2 || ny<2) return;
    const auto cross=[](XY a,XY b,XY edge) {
        return (b[0]-a[0])*edge[1]-(b[1]-a[1])*edge[0];
    };
    struct Opposite { std::size_t b,c; double inverse; };
    std::vector<std::vector<Opposite>> incident(rest.size());
    for (const auto& f : faces) for (unsigned d=0;d<3;++d) {
        const auto a=f[d],b=f[(d+1)%3],c=f[(d+2)%3];
        if (pinned[a]) continue;
        const auto r=cross(rest[a],rest[b],{rest[c][0]-rest[b][0],rest[c][1]-rest[b][1]});
        if (std::abs(r)>1.e-6) incident[a].push_back({b,c,1./r});
    }
    std::vector<double> gain(keys.size());
    auto done=pinned;
    for (unsigned pass=0;pass<12;++pass) {
        bool moved=false;
        for (std::size_t i=0;i<rest.size();++i) if (!done[i]) {
            std::fill(gain.begin(),gain.end(),1.);
            for (const auto& [b,c,inv] : incident[i])
                for (unsigned x=0;x+1<nx;++x) for (unsigned y=0;y+1<ny;++y) {
                    const auto base=x*ny+y;
                    const unsigned index[]{base,base+1,base+ny,base+ny+1};
                    const auto term=[](unsigned j,unsigned h) { return 3*(j/2+h/2)+j%2+h%2; };
                    double margin[9]{},loss[9]{},cost[4][4]{};
                    for (unsigned j=0;j<4;++j) for (unsigned h=0;h<4;++h) {
                        const auto k=index[j],l=index[h],t=term(j,h);
                        const XY edge{keys[l][c][0]-keys[l][b][0],keys[l][c][1]-keys[l][b][1]};
                        margin[t]+=cross(keys[k][i],keys[k][b],edge)*inv-.025;
                        cost[j][h]=std::max(0.,gain[k]*cross(keys[k][i],goal[k][i],edge)*inv);
                        loss[t]+=cost[j][h];
                    }
                    for (unsigned j=0;j<4;++j) {
                        double scale=1.;
                        for (unsigned h=0;h<4;++h) if (cost[j][h]>0.) {
                            const auto t=term(j,h);
                            scale=std::min(scale,std::max(0.,margin[t]/loss[t]));
                        }
                        gain[index[j]]*=scale;
                    }
                }
            done[i]=true;
            for (unsigned k=0;k<keys.size();++k) if (k!=neutral) {
                if (gain[k]<1.) done[i]=false;
                for (unsigned d=0;d<2;++d) {
                    auto& p=keys[k][i][d];
                    const auto next=std::lerp(p,goal[k][i][d],gain[k]);
                    moved|=std::abs(next-p)>1.e-7;
                    p=next;
                }
            }
        }
        if (!moved) break;
    }
}

// A one-corner step can stall along a row of nearly flat faces at a weld.
// Relax the remaining projection error inside the fitted outline.
// Per unit rest area the elastic energy is
// |F|^2/2 - log(det F) for the triangle's 2D deformation gradient F.
// It is invariant under rigid motion and resists loss of area. The
// RMS front displacement sets the length scale of the position term.
inline void relaxWeldFront(std::span<const XY> rest,std::span<const Face> faces,
        const std::vector<bool>& fixed,std::span<const XY> goal,std::vector<XY>& mesh) {
    double lengthSquared=0.;
    std::size_t count=0;
    for (std::size_t i=0;i<rest.size();++i) if (!fixed[i]) {
        const auto dx=goal[i][0]-mesh[i][0],dy=goal[i][1]-mesh[i][1];
        lengthSquared+=dx*dx+dy*dy;
        ++count;
    }
    if (!count || lengthSquared<1.e-10) return;
    lengthSquared/=count;
    struct Corner { std::size_t b,c; double det,position,stiffness; };
    std::vector<std::vector<Corner>> around(rest.size());
    for (const auto& f : faces) for (unsigned j=0;j<3;++j) {
        const auto i=f[j],b=f[(j+1)%3],c=f[(j+2)%3];
        if (fixed[i]) continue;
        const auto x=rest[c][0]-rest[b][0],y=rest[c][1]-rest[b][1];
        const auto det=(rest[b][0]-rest[i][0])*y-(rest[b][1]-rest[i][1])*x;
        if (std::abs(det)<=1.e-6) continue;
        const auto along=(rest[i][0]-rest[b][0])*x+(rest[i][1]-rest[b][1])*y;
        around[i].push_back({b,c,det,along/(x*x+y*y),(x*x+y*y)/std::abs(det)});
    }
    // Solve the 2x2 Newton system for one vertex with its neighbours
    // fixed. Its incident areas are affine in that vertex's position.
    for (unsigned pass=0;pass<256;++pass) {
        double change=0.;
        for (std::size_t j=0;j<rest.size();++j) {
            const auto i=pass%2 ? j : rest.size()-1-j;
            if (around[i].empty()) continue;
            const auto p=mesh[i];
            double gx=0.,gy=0.,xx=0.,yy=0.,xy=0.;
            for (const auto& [b,c,det,w,stiff] : around[i]) {
                const auto q=mesh[b],r=mesh[c];
                const auto area=(q[0]-p[0])*(r[1]-q[1])-(q[1]-p[1])*(r[0]-q[0]);
                if (area/det<=0.) { xx=-1.; break; }
                const auto x=(q[1]-r[1])/area,y=(r[0]-q[0])/area;
                const auto mag=std::abs(det),spring=mag/lengthSquared;
                gx+=spring*(p[0]-goal[i][0])+stiff*(p[0]-q[0]-w*(r[0]-q[0]))-mag*x;
                gy+=spring*(p[1]-goal[i][1])+stiff*(p[1]-q[1]-w*(r[1]-q[1]))-mag*y;
                xx+=spring+stiff+mag*x*x;
                yy+=spring+stiff+mag*y*y;
                xy+=mag*x*y;
            }
            const auto den=xx*yy-xy*xy;
            if (xx<=0. || den<=0.) continue;
            const auto dx=(xy*gy-yy*gx)/den,dy=(xy*gx-xx*gy)/den;
            double scale=1.;
            for (const auto& corner : around[i]) {
                const auto q=mesh[corner.b],r=mesh[corner.c];
                const auto area=(q[0]-p[0])*(r[1]-q[1])-(q[1]-p[1])*(r[0]-q[0]);
                const auto loss=(dx*(r[1]-q[1])-dy*(r[0]-q[0]))/area;
                if (loss>0.) scale=std::min(scale,.5/loss);
            }
            mesh[i]={p[0]+dx*scale,p[1]+dy*scale};
            change=std::max(change,scale*(std::abs(dx)+std::abs(dy)));
        }
        if (change<1.e-6) break;
    }
}

// A fitted panel has its own projection. Transfer an additional shoulder
// displacement only inside the welded patch. A triangle straddling its
// boundary also covers free chest material.
inline bool weldedFace(const Face& face,const std::vector<bool>& seam) {
    return std::ranges::all_of(face,[&](auto i) { return seam[i]; });
}

// Positive areas at the four corners do not imply positive area during
// bilinear interpolation. Project a violated constraint back onto its keys,
// leaving neutral and all welded vertices fixed.
template<class Inherited>
inline void protectInterpolation(std::span<const XY> rest,std::span<const Face> faces,
        const std::vector<bool>& pinned,unsigned nx,unsigned ny,unsigned neutral,
        std::vector<std::vector<XY>>& keys,const Inherited& inherited,bool preserveTransition=false) {
    if (nx<2 || ny<2) return;
    const auto area=[](XY a,XY b,XY c) {
        return (b[0]-a[0])*(c[1]-a[1])-(b[1]-a[1])*(c[0]-a[0]);
    };
    std::vector<bool> active(rest.size(),true),next(rest.size());
    std::vector<unsigned char> retries(rest.size());
    for (unsigned pass=0;;++pass) {
        // A welded key already contains the driver's motion at the anchors.
        // Restoring individual neighbours to the inherited grid tears that
        // transition. Relax the connected faces together until they settle.
        if (preserveTransition && pass>=512) break;
        std::fill(next.begin(),next.end(),false);
        bool changed=false;
        for (auto face : faces) {
            if (!active[face[0]] && !active[face[1]] && !active[face[2]]) continue;
            if (pinned[face[0]] && pinned[face[1]] && pinned[face[2]]) continue;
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
                if (!preserveTransition && pass>=24) {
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
