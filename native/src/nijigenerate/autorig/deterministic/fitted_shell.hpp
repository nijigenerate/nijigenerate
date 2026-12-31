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

    // A unit displacement measures how much of each free vertex's motion
    // can be supplied by the connected contact patch.
    std::vector<double> influence(std::size_t count) const {
        std::vector<XY> unit(count);
        for (const auto i : anchors) unit[i][0]=1.;
        apply(std::vector<XY>(count),unit,true);
        std::vector<double> result(count);
        for (const auto i : anchors) result[i]=1.;
        for (const auto& node : nodes)
            result[node.index]=std::clamp(unit[node.index][0],0.,1.);
        return result;
    }

    // Near the contact, carry the host's motion relative to rest across
    // the free margin. Transferring only the residual leaves the panel's
    // own foreshortening there and pulls its edge inside the host.
    bool follow(std::span<const XY> rest,std::span<const XY> free,std::span<const double> weight,
            std::vector<XY>& posed) const {
        if (anchors.empty()) return false;
        auto carried=posed;
        if (!apply(rest,carried,true)) carried.assign(rest.begin(),rest.end());
        for (const auto& node : nodes) {
            const auto i=node.index;
            if (weight[i]<=0.) continue;
            for (unsigned d=0;d<2;++d)
                posed[i][d]=carried[i][d]+(1.-weight[i])*(free[i][d]-rest[i][d]);
        }
        return true;
    }

    // A hanging trim follows its attachment as a whole. Continue the
    // nonuniform part of the seam motion over the free fabric, leaving its
    // own grid responsible for the drape. Do not move disconnected pieces.
    bool carryEdge(std::span<const XY> free,const std::vector<bool>& held,
            std::vector<XY>& posed) const {
        if (anchors.empty()) return false;
        XY shift{};
        for (auto i : anchors) for (unsigned d=0;d<2;++d)
            shift[d]+=(posed[i][d]-free[i][d])/anchors.size();
        auto base=std::vector<XY>(free.begin(),free.end());
        for (std::size_t i=0;i<base.size();++i) if (!held[i])
            for (unsigned d=0;d<2;++d) base[i][d]+=shift[d];
        auto result=base;
        for (auto i : anchors) result[i]=posed[i];
        apply(base,result,true);
        posed.swap(result);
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

    // A contour passes continuously between stations. Do not interpolate
    // across an empty section (a cut in the drawing or a missing front).
    Span slice(double y,bool frontOnly=false) const {
        const auto& line=frontOnly ? front[0] : rows[0];
        const auto t=station(0,y);
        const auto j=int(t);
        const auto& a=line[j];
        const auto& b=line[std::min(j+1,count-1)];
        if (!a.valid() || !b.valid()) return line[int(t+.5)];
        return {std::lerp(a.low,b.low,t-j),std::lerp(a.high,b.high,t-j)};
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

// Bound the gradient of the displacement, not its absolute value. On
// a sliver all three edges can remain short while the correction across
// its altitude creates arbitrarily large shear. Use the longest edge and
// the perpendicular to it as a local orthogonal basis.
inline void constrain(std::span<const XY> inherited,std::span<const Face> faces,
        const std::vector<bool>& pinned,std::vector<XY>& mesh) {
    struct Edge { std::size_t a,b; double limit; };
    struct Height { Face face; double t,limit,inverse; };
    std::vector<Edge> edges;
    std::vector<Height> heights;
    edges.reserve(faces.size()*3);
    heights.reserve(faces.size());
    for (auto f : faces) {
        if (pinned[f[0]] && pinned[f[1]] && pinned[f[2]]) continue;
        const auto length=[&](unsigned a,unsigned b) {
            const auto u=inherited[f[a]],v=inherited[f[b]];
            return std::hypot(u[0]-v[0],u[1]-v[1]);
        };
        if (length(0,2)>length(0,1)) std::swap(f[1],f[2]);
        if (length(1,2)>length(0,1)) std::swap(f[0],f[2]);
        const auto l=length(0,1);
        if (l<=1.e-8) continue;
        const auto a=inherited[f[0]],b=inherited[f[1]],c=inherited[f[2]];
        const auto x=(b[0]-a[0])/l,y=(b[1]-a[1])/l;
        const auto t=((c[0]-a[0])*x+(c[1]-a[1])*y)/l;
        const auto h=std::abs((c[0]-a[0])*y-(c[1]-a[1])*x);
        const auto weight=(pinned[f[0]] ? 0. : (1.-t)*(1.-t))+
            (pinned[f[1]] ? 0. : t*t)+(pinned[f[2]] ? 0. : 1.);
        if (weight>1.e-10) heights.push_back({f,t,.5*h,1./weight});
    }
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
        for (const auto& [f,t,limit,inverse] : heights) {
            const auto [a,b,c]=f;
            XY error;
            for (unsigned d=0;d<2;++d) {
                const auto delta=[&](auto i) { return mesh[i][d]-inherited[i][d]; };
                error[d]=delta(c)-std::lerp(delta(a),delta(b),t);
            }
            const auto norm=std::hypot(error[0],error[1]);
            if (norm<=limit+1.e-6) continue;
            const auto gain=(1.-limit/norm)*inverse;
            for (unsigned d=0;d<2;++d) {
                const auto correction=gain*error[d];
                if (!pinned[a]) mesh[a][d]+=(1.-t)*correction;
                if (!pinned[b]) mesh[b][d]+=t*correction;
                if (!pinned[c]) mesh[c][d]-=correction;
            }
            changed=true;
        }
        if (!changed) break;
    }
}

// Fit a continuous displacement field on the same connected sheet. Penalize
// differences between nearby corrections, not between vertex positions:
// a constant translation and all of the original folds then survive intact.
// Use the profile sampling interval as the unit of length. Long edges across
// a sparse interior should not pull opposite sides towards each other.
inline void smoothFit(std::span<const XY> base,std::span<const Face> faces,
        const std::vector<bool>& fixed,std::vector<XY>& mesh) {
    Span extent[2];
    for (const auto p : base) for (unsigned d=0;d<2;++d) extent[d].include(p[d]);
    const auto radius=2.*std::max(extent[0].width(),extent[1].width())/(Profile::count-1);
    if (radius<=1.e-8) return;
    struct Edge { std::size_t i,j; double weight; };
    std::vector<Edge> edges;
    std::vector<double> mass(base.size(),1.);
    for (const auto& face : faces) for (unsigned k=0;k<3;++k) {
        const auto i=face[k],j=face[(k+1)%3];
        const auto dx=base[i][0]-base[j][0],dy=base[i][1]-base[j][1];
        const auto u=(dx*dx+dy*dy)/(radius*radius);
        if (u>=1. || (fixed[i] && fixed[j])) continue;
        const auto w=(1.-u)*(1.-u);
        edges.push_back({i,j,w});
        mass[i]+=w;
        mass[j]+=w;
    }
    if (edges.empty()) return;
    std::vector<XY> desired(mesh.size());
    for (std::size_t i=0;i<mesh.size();++i) if (!fixed[i])
        for (unsigned d=0;d<2;++d) desired[i][d]=mesh[i][d]-base[i][d];
    auto delta=desired,next=desired;
    for (unsigned pass=0;pass<16;++pass) {
        next=desired;
        for (const auto& [i,j,w] : edges) for (unsigned d=0;d<2;++d) {
            if (!fixed[i]) next[i][d]+=w*delta[j][d];
            if (!fixed[j]) next[j][d]+=w*delta[i][d];
        }
        for (std::size_t i=0;i<next.size();++i) for (auto& x : next[i]) x/=mass[i];
        next.swap(delta);
    }
    for (std::size_t i=0;i<mesh.size();++i) if (!fixed[i])
        for (unsigned d=0;d<2;++d) mesh[i][d]=base[i][d]+delta[i][d];
}

// Estimate the local affine motion of a continuous sheet. Weight by local
// spacing (square root of incident area) to balance dense outline samples
// against the larger interior faces. Never cross a cut or a fixed seam.
inline void fairSurfaceKeys(std::span<const XY> rest,std::span<const Face> faces,
        const std::vector<bool>& fixed,unsigned nx,unsigned ny,unsigned neutral,
        std::vector<std::vector<XY>>& keys,bool cover=false) {
    if (nx<2 || ny<2 || rest.empty()) return;
    const auto movable=[&](unsigned k) { return cover ? k!=neutral : k/ny!=neutral/ny; };
    const auto n=rest.size();
    std::vector<std::vector<std::size_t>> adjacent(n);
    std::vector<double> mass(n);
    double area=0.;
    for (const auto& f : faces) {
        const auto a=rest[f[0]],b=rest[f[1]],c=rest[f[2]];
        const auto m=.5*std::abs((b[0]-a[0])*(c[1]-a[1])-(b[1]-a[1])*(c[0]-a[0]));
        area+=m;
        for (auto i : f) {
            mass[i]+=m;
            for (auto j : f) if (j!=i) adjacent[i].push_back(j);
        }
    }
    // Use a fraction of the sheet size, independent of the PSD resolution.
    // A continuous cover spans several supports. Keep its local patch
    // smaller to preserve the saddle between the two projected surfaces.
    const auto radius=(cover ? .2 : .4)*std::sqrt(area);
    if (radius<=1.e-6) return;
    struct Neighbor { std::size_t index; double w,x,y; };
    std::vector<Neighbor> patch;
    std::vector<std::size_t> seen(n,n);
    auto smooth=keys;
    std::vector<std::vector<XY>> local(keys.size(),std::vector<XY>(n));
    for (std::size_t i=0;i<n;++i) if (!fixed[i]) {
        patch.clear();
        const auto include=[&](std::size_t j) {
            if (seen[j]==i) return;
            seen[j]=i;
            const auto x=(rest[j][0]-rest[i][0])/radius,y=(rest[j][1]-rest[i][1])/radius;
            const auto r=1.-x*x-y*y;
            if (r>0.) patch.push_back({j,std::sqrt(mass[j])*r*r,x,y});
        };
        include(i);
        double sum=0.,sx=0.,sy=0.,xx=0.,xy=0.,yy=0.;
        for (std::size_t h=0;h<patch.size();++h) {
            const auto [j,w,x,y]=patch[h];
            if (!fixed[j]) for (auto v : adjacent[j]) include(v);
            sum+=w; sx+=w*x; sy+=w*y;
            xx+=w*x*x; xy+=w*x*y; yy+=w*y*y;
        }
        // First row of the inverse normal matrix for the tangent plane.
        const auto a=xx*yy-xy*xy,b=sy*xy-sx*yy,c=sx*xy-sy*xx;
        const auto det=a*sum+b*sx+c*sy;
        if (det<=1.e-9*sum*sum*sum) continue;
        for (auto& [j,w,x,y] : patch) w*=(a+b*x+c*y)/det;
        for (unsigned k=0;k<keys.size();++k) if (movable(k)) {
            auto p=keys[k][i];
            for (const auto& q : patch) for (unsigned d=0;d<2;++d)
                p[d]+=q.w*(keys[k][q.index][d]-keys[k][i][d]);
            smooth[k][i]=p;
            for (unsigned d=0;d<2;++d) local[k][i][d]=keys[k][i][d]-p[d];
        }
    }
    // Only regularize the non-affine residual. Translation, rotation and
    // uniform stretches in each key survive even on a curved motion path.
    // Minimize data error + a tangent-plane penalty + adjacent key differences.
    // Hold the frontal grid on a base. A cover follows its supports in
    // pitch as well as yaw, so only its neutral pose is fixed.
    auto residual=local,next=local;
    constexpr double planeWeight=8.,neighborWeight=2.;
    for (unsigned pass=0;pass<8;++pass) {
        for (unsigned x=0;x<nx;++x) for (unsigned y=0;y<ny;++y) {
            const auto k=x*ny+y;
            if (!movable(k)) continue;
            for (std::size_t i=0;i<n;++i) if (!fixed[i]) {
                auto rhs=local[k][i];
                double weight=1.+planeWeight;
                const auto include=[&](unsigned j) {
                    for (unsigned d=0;d<2;++d) rhs[d]+=neighborWeight*residual[j][i][d];
                    weight+=neighborWeight;
                };
                if (x) include(k-ny);
                if (x+1<nx) include(k+ny);
                if (y) include(k-1);
                if (y+1<ny) include(k+1);
                for (unsigned d=0;d<2;++d) next[k][i][d]=rhs[d]/weight;
            }
        }
        residual.swap(next);
    }
    for (unsigned k=0;k<keys.size();++k) if (movable(k))
        for (std::size_t i=0;i<n;++i) if (!fixed[i]) for (unsigned d=0;d<2;++d)
            keys[k][i][d]=smooth[k][i][d]+residual[k][i][d];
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

// An illustration may use the same layers above and below the waist, or
// draw details inside a larger panel. Resolve the two edges independently
// at rest so a turn cannot transfer the rim to a different layer.
struct PanelRim {
    std::array<Span,Profile::count> rows;

    void include(const Profile& panel,std::span<const XY> ink) {
        for (const auto p : ink) {
            if (p[1]<panel.bounds[1].low || p[1]>panel.bounds[1].high) continue;
            rows[int(panel.station(0,p[1])+.5)].include(p[0]);
        }
    }

    void pinInterior(const Profile& panel,std::span<const XY> ink,std::span<const XY> rest,
            std::vector<bool>& fixed) const {
        PanelRim layer;
        layer.include(panel,ink);
        const auto step=panel.bounds[1].width()/(Profile::count-1);
        for (std::size_t i=0;i<rest.size();++i) {
            const auto p=rest[i];
            const auto j=int(panel.station(0,p[1])+.5);
            const auto& whole=rows[j];
            const auto& part=layer.rows[j];
            if (p[1]<panel.bounds[1].low || p[1]>panel.bounds[1].high ||
                    !whole.valid() || !part.valid()) {
                fixed[i]=true;
                continue;
            }
            const unsigned side=p[0]>.5*(whole.low+whole.high);
            const auto& surface=panel.rows[0][j];
            // The visible artwork is a subset of the fitted mask. A clip
            // or a hidden panel may leave a trim as the outermost sample
            // without that trim actually reaching the fitted contour.
            if (std::abs(part.edge(side)-whole.edge(side))>step ||
                !surface.valid() || std::abs(part.edge(side)-surface.edge(side))>
                    std::hypot(panel.bounds[0].width(),panel.bounds[1].width())*2./(Profile::count-1))
                fixed[i]=true;
        }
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
        const auto row=volume.slice(y);
        if (!row.valid()) continue;
        result.rows[0][i]=row;
        result.front[0][i]=volume.slice(y,true);
        result.bounds[0].include(row.low);
        result.bounds[0].include(row.high);
    }
    return result;
}

inline void fitOutlineRows(const Profile& rest,const Profile& posed,std::span<const XY> drawing,
        std::span<const XY> inherited,std::span<const Face> faces,const std::vector<bool>& pinned,
        std::vector<XY>& mesh,std::span<const XY> front={},std::span<const double> freedom={},
        bool panel=false) {
    if (drawing.empty() || drawing.size()!=inherited.size()) return;
    const Profile paint(drawing),current(inherited,{},drawing);
    const auto base=atDrawingRows(rest,paint),target=atDrawingRows(posed,current);
    if (!base.bounds[0].valid() || !target.bounds[0].valid()) return;
    const Correction correction(base,target,paint,current);
    const auto before=mesh;
    for (std::size_t i=0;i<mesh.size();++i) if (!pinned[i]) {
        const auto p=mesh[i];
        if (p[1]<current.bounds[1].low || p[1]>current.bounds[1].high) continue;
        const auto span=current.slice(p[1]),rim=target.slice(p[1]);
        if (!span.valid() || !rim.valid()) continue;
        auto dx=correction.delta(p)[0];
        if (panel) {
            // At a cut or a change of layer the extrema of consecutive
            // rows need not belong to the same piece. Bound the proposed
            // motion by the remaining interval on this side at this height.
            const unsigned side=p[0]>.5*(span.low+span.high);
            const auto gap=rim.edge(side)-span.edge(side);
            dx=std::clamp(dx,std::min(0.,gap),std::max(0.,gap));
        }
        if (!front.empty()) {
            // A second measurement can only continue a side that already
            // extends beyond the projected front. Never pull it back through
            // the front or accumulate a correction on the receding edge.
            const auto outward=p[0]-.5*(span.low+span.high);
            if (dx*outward<=0. || (p[0]-front[i][0])*outward<=0.) continue;
            const unsigned side=outward>0.;
            const auto gap=rim.edge(side)-span.edge(side);
            if (gap*outward<=0.) continue;
            dx=std::copysign(std::min(std::abs(gap),std::abs(dx)),dx);
        }
        // Retain the same joint support as the fitted front when matching the rim.
        mesh[i][0]+=freedom.empty() ? dx : dx*freedom[i];
    }
    smoothFit(before,faces,pinned,mesh);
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
        std::vector<std::vector<XY>>& keys,const Inherited& inherited,bool preserveTransition=false,
        bool holdFrontal=false,bool holdTurns=false) {
    if (nx<2 || ny<2) return;
    const auto held=[&](unsigned k) {
        if (holdTurns && (k/ny==0 || k/ny+1==nx)) return true;
        return holdFrontal ? k/ny==neutral/ny : k==neutral;
    };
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
                for (unsigned j=0;j<4;++j) if (held(index[j])) movable-=weight[j];
                if (movable<1.e-10) return;
                // The fixed pitch-only key may already be thinner than
                // the requested margin. Fade it with the available motion.
                auto minimum=std::max(.025*std::abs(original)*(holdFrontal ? movable : 1.),
                    roundoff*movable);
                // Do not stretch a free key to undo an inversion that
                // already exists at a locked corner of the parameter cell.
                if (holdTurns) for (unsigned j=0;j<4;++j) if (held(index[j])) {
                    const auto& corner=keys[index[j]];
                    minimum+=weight[j]*std::min(0.,area(corner[face[0]],corner[face[1]],corner[face[2]]));
                }
                const auto deficit=minimum-area(p[0],p[1],p[2]);
                if (deficit<=std::abs(minimum)*1.e-3) return;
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
                        for (unsigned j=0;j<keys.size();++j) if (!held(j))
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
                for (unsigned j=0;j<4;++j) if (!held(index[j])) total+=weight[j]*weight[j];
                if (scale*total<1.e-12) return;
                // With little leverage near a held key, move at most one
                // opposite edge length before revisiting neighbouring faces.
                const auto gain=deficit/(scale*total);
                const auto step=holdFrontal ? std::min(gain,1.) : gain;
                for (unsigned j=0;j<4;++j) if (!held(index[j]) && weight[j]>0.)
                    for (unsigned i=0;i<3;++i) for (unsigned d=0;d<2;++d)
                        keys[index[j]][face[i]][d]+=grad[i][d]*(step*weight[j]);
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

// Only a physical weld stops motion on a connected cover. The extent
// of the support's displacement field is not an attachment boundary.
inline std::vector<bool> motionPins(std::span<const Face> faces,const std::vector<bool>& welded,
        const std::vector<bool>& contact) {
    std::vector<std::vector<std::size_t>> edges(welded.size());
    for (const auto& f : faces) for (auto i : f) for (auto j : f)
        if (i!=j && !welded[i] && !welded[j]) edges[i].push_back(j);
    std::vector<bool> held(welded.size(),true);
    std::vector<std::size_t> queue;
    for (std::size_t i=0;i<contact.size();++i) if (contact[i] && !welded[i]) {
        held[i]=false;
        queue.push_back(i);
    }
    for (std::size_t k=0;k<queue.size();++k)
        for (auto j : edges[queue[k]]) if (held[j]) {
            held[j]=false;
            queue.push_back(j);
        }
    return held;
}

// The derivative of each material triangle is affine in the key values.
// Bound its maximum stretch and the minimum eigenvalue of its symmetric
// part. Both bounds survive bilinear interpolation, including between keys
// where thin triangles can turn inside out even at four valid corners.
inline void limitContactStrain(std::span<const XY> rest,std::span<const Face> faces,
        const std::vector<bool>& pinned,std::vector<XY>& points) {
    std::vector<bool> active(rest.size(),true),next(rest.size());
    for (unsigned pass=0;pass<512;++pass) {
        std::fill(next.begin(),next.end(),false);
        bool changed=false;
        for (std::size_t t=0;t<faces.size();++t) {
            const auto f=faces[pass%2 ? faces.size()-1-t : t];
            const auto [i,j,k]=f;
            if (!active[i] && !active[j] && !active[k]) continue;
            const auto u=rest[j][0]-rest[i][0],v=rest[k][0]-rest[i][0];
            const auto w=rest[j][1]-rest[i][1],z=rest[k][1]-rest[i][1];
            const auto det=u*z-v*w;
            if (std::abs(det)<1.e-6) continue;
            const auto x=points[j][0]-points[i][0],y=points[k][0]-points[i][0];
            const auto h=points[j][1]-points[i][1],l=points[k][1]-points[i][1];
            const auto a=(x*z-y*w)/det,b=(y*u-x*v)/det,c=(h*z-l*w)/det,d=(l*u-h*v)/det;
            const auto minimum=.5*(a+d-std::hypot(a-d,b+c));
            const auto xx=a*a+c*c,xy=a*b+c*d,yy=b*b+d*d;
            const auto maximum=std::sqrt(.5*(xx+yy+std::hypot(xx-yy,2.*xy)));
            constexpr double floor=.1,ceiling=1.85;
            if (minimum>=floor-.001 && maximum<=ceiling+.001) continue;
            const bool stretch=maximum-ceiling>floor-minimum;
            const auto angle=.5*(stretch ? std::atan2(2.*xy,xx-yy) : std::atan2(-b-c,d-a));
            const auto s=std::cos(angle),r=std::sin(angle);
            const XY dir=stretch ? XY{(a*s+b*r)/maximum,(c*s+d*r)/maximum} : XY{s,r};
            const double p=(z*s-v*r)/det,q=(u*r-w*s)/det;
            const double weight[]{-p-q,p,q};
            double denom=0.;
            for (unsigned m=0;m<3;++m) if (!pinned[f[m]]) denom+=weight[m]*weight[m];
            if (denom*det*det<1.e-12) continue;
            // Near a fixed edge the remaining vertex may have almost no
            // leverage in this direction. Bound a single move by the
            // local size of the triangle before updating the gradient.
            const auto travel=std::sqrt((u*u+v*v+w*w+z*z)/denom);
            const auto step=std::clamp((stretch ? ceiling-maximum : floor-minimum)/denom,-travel,travel);
            for (unsigned m=0;m<3;++m) if (!pinned[f[m]]) {
                for (unsigned axis=0;axis<2;++axis) points[f[m]][axis]+=step*weight[m]*dir[axis];
                next[f[m]]=true;
            }
            changed=true;
        }
        if (!changed) break;
        active.swap(next);
    }
}

// Yaw changes the visible rim, but the same material point has only one
// pitch displacement. Fit one vertical residual per pitch in least squares
// over all yaw samples. Keep actual vertical motion of the projected
// material (or its supporting triangles), including on a tilted rig.
inline void sharePitchResidual(const std::vector<bool>& fixed,unsigned nx,unsigned ny,unsigned neutral,
        std::vector<std::vector<XY>>& keys,std::span<const std::vector<XY>> reference) {
    if (nx<2 || ny<2 || keys.size()!=nx*ny || reference.size()!=keys.size() || neutral>=keys.size()) return;
    for (unsigned k=0;k<keys.size();++k)
        if (keys[k].size()!=fixed.size() || reference[k].size()!=fixed.size()) return;
    for (unsigned y=0;y<ny;++y) {
        for (std::size_t i=0;i<fixed.size();++i) if (!fixed[i]) {
            double residual=0.;
            if (y==neutral%ny) {
                // The drawing constrains this row at the rest key only.
                residual=keys[neutral][i][1]-reference[neutral][i][1];
            } else {
                for (auto k=y;k<keys.size();k+=ny)
                    residual+=keys[k][i][1]-reference[k][i][1];
                residual/=nx;
            }
            for (auto k=y;k<keys.size();k+=ny) if (k!=neutral)
                keys[k][i][1]=reference[k][i][1]+residual;
        }
    }
}

// Couple the residual over the projected material trajectory. Curvature
// of the trajectory itself (rotation or a moving contact) is intentional.
inline void fairPoseKeys(std::span<const XY> rest,std::span<const Face> faces,
        const std::vector<bool>& fixed,unsigned nx,unsigned ny,unsigned neutral,
        std::vector<std::vector<XY>>& keys,std::span<const std::vector<XY>> reference,bool cover=false,
        bool sharedPitch=false) {
    if (nx<3 || !ny || keys.size()!=nx*ny || reference.size()!=keys.size()) return;
    if (cover) {
        // A cover samples several support triangles. Filter the local
        // difference from the fitted tangent plane, preserving its broad
        // motion and the physical seams. Validate the end poses before
        // using them as boundary values for the angular solve.
        auto surface=keys;
        fairSurfaceKeys(rest,faces,fixed,nx,ny,neutral,surface);
        for (unsigned k=0;k<keys.size();++k) if (k/ny!=neutral/ny)
            smoothFit(surface[k],faces,fixed,keys[k]);
        protectInterpolation(rest,faces,fixed,nx,ny,neutral,keys,
            [&](unsigned k,std::size_t i){return surface[k][i];},true,true);
    }
    if (sharedPitch) sharePitchResidual(fixed,nx,ny,neutral,keys,reference);
    const auto original=keys;
    // Keep the solved frontal contacts and the full-turn silhouettes.
    constexpr double dataWeight=.5;
    for (unsigned pass=0;pass<32;++pass) {
        double largest=0.;
        for (unsigned j=0;j<nx*ny;++j) {
            const auto k=pass%2 ? nx*ny-1-j : j;
            const auto x=k/ny,y=k%ny;
            if (!x || x+1==nx || x==neutral/ny) continue;
            for (std::size_t i=0;i<rest.size();++i) if (!fixed[i]) {
                XY rhs{original[k][i][0]*dataWeight,original[k][i][1]*dataWeight};
                double diagonal=dataWeight;
                const auto stencil=[&](unsigned a,unsigned b,double wa,double wb,double weight) {
                    diagonal+=weight;
                    for (unsigned d=0;d<2;++d)
                        rhs[d]+=weight*(reference[k][i][d]+wa*(keys[a][i][d]-reference[a][i][d])+
                            wb*(keys[b][i][d]-reference[b][i][d]));
                };
                const auto bend=[&](unsigned pos,unsigned size,unsigned stride,double weight) {
                    if (pos>=2) stencil(k-stride,k-2*stride,2.,-1.,weight);
                    if (pos>0 && pos+1<size) stencil(k-stride,k+stride,.5,.5,4.*weight);
                    if (pos+2<size) stencil(k+stride,k+2*stride,2.,-1.,weight);
                };
                bend(x,nx,ny,1.);
                bend(y,ny,1,.25);
                for (unsigned d=0;d<2;++d) {
                    // A pitch-only residual has no independent yaw degrees
                    // of freedom. The pitch stencil would otherwise change
                    // its height only at the unlocked intermediate keys.
                    if (d==1 && sharedPitch) continue;
                    auto& value=keys[k][i][d];
                    const auto next=rhs[d]/diagonal;
                    largest=std::max(largest,std::abs(next-value));
                    value=next;
                }
            }
        }
        if (largest<1.e-6) break;
    }
    // Only the host has a solved full-turn silhouette. Its cover can
    // still fold between two extreme pitch keys at a fixed full yaw.
    protectInterpolation(rest,faces,fixed,nx,ny,neutral,keys,
        [&](unsigned k,std::size_t i){return original[k][i];},true,true,!cover);
}

} // namespace nijigenerate::autorig::deterministic::native_detail::shell
