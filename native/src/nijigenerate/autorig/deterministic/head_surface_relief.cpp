#include "detail/head_surface_fit.hpp"
#include "linear.hpp"
#include <numbers>

namespace nijigenerate::autorig::deterministic::head_surface {
namespace {
constexpr auto columns=reference::columns;
constexpr auto middle=reference::faceColumns/2;
constexpr std::size_t nasalTop=30, nasalBase=33;

// The painted rim is the boundary of a texture chart, not the widest part
// of the skull. Continue the forehead around that rim on the same ellipse.
void roundForehead(std::vector<Point3>& mesh, const FacialFeatures& features) {
    constexpr auto first=reference::faceFirst;
    constexpr auto right=reference::faceColumns-1;
    const auto point=[&](std::size_t row,std::size_t col) -> Point3& {return mesh[row*columns+col];};
    const double top=point(first,middle)[1];
    double brow=point(nasalTop,middle)[1];
    for (const auto& aperture : features.eyeBounds) brow=std::min(brow,aperture[1]);
    if (features.eyeBounds.empty())
        brow=std::lerp(top,point(reference::faceLast,middle)[1],reference::eyeY);
    std::size_t base=first;
    while (base+1<nasalTop && point(base+1,middle)[1]<=brow) ++base;
    const double baseY=point(base,middle)[1], front=point(base,middle)[2];
    if (base<=first+2 || baseY<=top) return;
    double back=front;
    for (std::size_t c=right;c<columns;++c) back=std::min(back,point(base,c)[2]);
    const double depth=(front-back)/2., centerZ=std::midpoint(front,back);
    if (depth<=1e-6) return;
    const double firstRadius=std::clamp((point(first,middle)[2]-centerZ)/depth,.20,.85);
    const double height=(baseY-top)/std::sqrt(1.-firstRadius*firstRadius);
    const auto radiusAt=[&](double y){
        const double v=std::clamp((baseY-y)/height,0.,1.);
        return std::sqrt((1.-v)*(1.+v));
    };
    double width=0.;
    for (std::size_t r=first;r<=base;++r)
        width=std::max(width,(point(r,right)[0]-point(r,0)[0])/(2.*radiusAt(point(r,middle)[1])));
    if (width<=1e-6) return;
    // Reserve an angular interval at the temples for the side of the cranium.
    width*=1.025;
    const double firstAngle=std::asin(std::clamp((point(first,right)[0]-point(first,0)[0])/
        (2.*width*firstRadius),0.,1.));
    // Fit one cross-section through the anterior half of the dome. Independent
    // fits at each height can flatten one band and leave a ridge at the next.
    // Blend the observed arch with an ellipse in log-ratio space; the pole
    // then has the same depth profile as the neighboring forehead rings.
    double logRatio=0., totalHeight=0.;
    for (std::size_t r=first+1;r<base;++r) {
        const double y=point(r,middle)[1], radius=radiusAt(y);
        const double u=std::clamp((point(r,right)[0]-point(r,0)[0])/(2.*width*radius),0.,1.);
        const double t=.5*(1.+std::sqrt(1.-u*u));
        const double relief=point(r,middle)[2]-std::midpoint(point(r,0)[2],point(r,right)[2]);
        if (t>=1. || relief<=0.) continue;
        const double q=std::clamp(1.-relief/(2.*depth*radius),.01,.9999);
        const double weight=u*u*(y-point(r-1,middle)[1]);
        logRatio+=weight*std::log(std::clamp(t*(1.-q)/(q*(1.-t)),.22,2.));
        totalHeight+=weight;
    }
    const double depthRatio=totalHeight>0. ? std::exp(.5*logRatio/totalHeight) : 1.;
    for (std::size_t r=0;r<base;++r) {
        const bool cap=r<first;
        const double polar=std::asin(firstRadius)*double(r)/first;
        const double y=cap ? baseY-height*std::cos(polar) : point(r,middle)[1];
        const double radius=cap ? std::sin(polar) : radiusAt(y);
        const double center=std::midpoint(point(cap?first:r,0)[0],point(cap?first:r,right)[0]);
        const double edge=cap ? std::lerp(std::numbers::pi/2,firstAngle,ease(double(r)/first)) :
            std::asin(std::clamp((point(r,right)[0]-center)/(width*radius),0.,1.));
        const double blend=ease((baseY-y)/(.76*(baseY-top)));
        for (std::size_t c=0;c<columns;++c) {
            auto& p=point(r,c);
            double angle;
            if (c<=right) angle=cap ? std::lerp(-edge,edge,double(c)/right) :
                std::asin(std::clamp((p[0]-center)/(width*radius),-1.,1.));
            else angle=std::lerp(edge,2.*std::numbers::pi-edge,double(c-right)/(columns-right));
            const double t=.5*(1.+std::cos(angle));
            const double z=t/(t+depthRatio*(1.-t));
            const Point3 target{center+width*radius*std::sin(angle),y,centerZ+depth*radius*(2.*z-1.)};
            if (cap || c>right) {
                p[0]=std::lerp(p[0],target[0],blend);
                p[1]=std::lerp(p[1],target[1],blend);
            }
            p[2]=std::lerp(p[2],target[2],blend);
        }
    }
}

// Minimize changes of curvature along the bridge. Both ends and the nose cap
// retain their measured positions; differences use the fitted row spacing.
void fairBridge(std::vector<Point3>& mesh) {
    for (std::size_t col=1; col+1<reference::faceColumns; ++col) {
        std::array<double,8> h;
        for (std::size_t i=0;i<h.size();++i)
            h[i]=mesh[(24+i)*columns+col][1]-mesh[(23+i)*columns+col][1];
        auto sorted=h;
        std::ranges::sort(sorted);
        if (sorted.front()<=1e-8) continue;
        const double spacing=std::midpoint(sorted[3],sorted[4]);
        for (auto& x : h) x/=spacing;
        std::array<std::array<double,9>,7> curvature{};
        for (std::size_t i=0;i<7;++i) {
            const double span=std::midpoint(h[i],h[i+1]);
            curvature[i][i]=1./(h[i]*span);
            curvature[i][i+2]=1./(h[i+1]*span);
            curvature[i][i+1]=-curvature[i][i]-curvature[i][i+2];
        }
        auto matrix=linear::ngRigZeroMatrix(18,5), target=linear::ngRigZeroMatrix(18,1);
        for (std::size_t i=0;i<5;++i) matrix[i][i]=1.;
        for (std::size_t i=0;i<13;++i) for (std::size_t j=0;j<9;++j) {
            const double k=i<7 ? 2.*curvature[i][j] : 4.*(curvature[i-6][j]-curvature[i-7][j]);
            target[5+i][0]-=k*mesh[(23+j)*columns+col][2];
            if (j>=2 && j<7) matrix[5+i][j-2]=k;
        }
        const auto move=linear::ngRigLeastSquares(matrix,target);
        const double side=std::min(1.,std::min(col,reference::faceColumns-1-col)/4.);
        for (std::size_t i=0;i<5;++i) mesh[(25+i)*columns+col][2]+=side*side*move[i][0];
    }
}

// Where the forehead hands off to the eye sockets, the painted temple can
// spring forward between two recessed sections. That excess depth becomes
// lateral travel in yaw. Carry the two sections through the brow instead.
void fairTemples(std::vector<Point3>& mesh, std::span<const EyePatch> eyes) {
    constexpr auto first=reference::faceFirst;
    constexpr auto right=reference::faceColumns-1;
    for (const std::size_t rim : {std::size_t{0},right}) {
        const auto at=[&](std::size_t row) -> const Point3& {return mesh[row*columns+rim];};
        const auto& browSide=at(nasalTop);
        const auto eye=std::ranges::min_element(eyes,{},[&](const EyePatch& e) {
            return std::abs(e.center[0]-browSide[0]);
        });
        if (eye==eyes.end() || eye->vertical[1]<=0.) continue;
        const double midX=mesh[nasalTop*columns+middle][0];
        if ((eye->center[0]-midX)*(browSide[0]-midX)<=0.) continue;
        const double eyeY=eye->center[1], upperEye=eyeY-1./eye->vertical[1];
        auto upper=first, lower=first;
        for (auto r=first+1;r<=nasalTop && at(r)[1]<=eyeY;++r) {
            if (at(r)[1]<upperEye) {
                if (at(r)[2]<at(upper)[2]) upper=r;
                lower=r;
            } else if (at(r)[2]<at(lower)[2]) lower=r;
        }
        if (lower<=upper+2) continue;
        const auto start=at(upper), end=at(lower);
        if (end[1]<=start[1]) continue;
        for (auto r=upper+1;r<lower;++r) {
            const auto edge=at(r);
            const double t=(edge[1]-start[1])/(end[1]-start[1]);
            const double limit=std::lerp(start[2],end[2],t*t*(3.-2.*t));
            const double excess=edge[2]-limit;
            const double extent=edge[0]-eye->center[0];
            if (excess<=0. || std::abs(extent)<1e-6) continue;
            for (std::size_t c=0;c<columns;++c) {
                auto& p=mesh[r*columns+c];
                const double weight=c<=right ? ease((p[0]-eye->center[0])/extent) :
                    1.-ease(double(rim==0 ? columns-c : c-right)/(.5*(columns-right)));
                p[2]-=weight*excess;
            }
        }
    }
}

// The painted facial rim need not be convex, but the cranium behind it must
// support the temple. Compare widths at the same physical depth: successive
// mesh columns wind around the head at different angles on different rings.
void supportCranium(std::vector<Point3>& mesh) {
    constexpr auto rim=reference::faceColumns-1;
    constexpr auto half=(columns-rim+1)/2;
    const auto original=mesh;
    for (const int side : {-1,1}) {
        const auto col=[&](std::size_t k) {return side>0 ? rim+k : (columns-k)%columns;};
        for (std::size_t r=1;r<nasalBase;++r) for (std::size_t k=1;k<half;++k) {
            auto& point=mesh[r*columns+col(k)];
            std::array<Point2,nasalBase+1> samples{};
            std::size_t count=0;
            for (std::size_t row=0;row<=nasalBase;++row) {
                std::optional<Point2> outer;
                for (std::size_t j=1;j<=half;++j) {
                    const auto& a=original[row*columns+col(j-1)];
                    const auto& b=original[row*columns+col(j)];
                    const double dz=b[2]-a[2];
                    if (std::abs(dz)<1e-8) continue;
                    const double t=(point[2]-a[2])/dz;
                    if (t<0. || t>1.) continue;
                    const Point2 hit{std::lerp(a[1],b[1],t),side*std::lerp(a[0],b[0],t)};
                    if (!outer || hit[1]>(*outer)[1]) outer=hit;
                }
                if (outer) samples[count++]=*outer;
            }
            // The upper envelope of half-width against height bridges only
            // inward dips. The facial rim and the occipital midline anchor it.
            std::sort(samples.begin(),samples.begin()+count,[](const Point2& a,const Point2& b) {
                return a[0]==b[0] ? a[1]<b[1] : a[0]<b[0];
            });
            std::array<Point2,nasalBase+1> hull{};
            std::size_t n=0;
            for (std::size_t j=0;j<count;++j) {
                const auto h=samples[j];
                if (n && h[0]==hull[n-1][0]) --n; // sorted narrower first
                while (n>=2) {
                    const auto a=hull[n-2], b=hull[n-1];
                    if ((h[1]-b[1])*(b[0]-a[0])<(b[1]-a[1])*(h[0]-b[0])) break;
                    --n;
                }
                hull[n++]=h;
            }
            for (std::size_t j=1;j<n;++j) {
                const auto a=hull[j-1], b=hull[j];
                if (point[1]<a[0] || point[1]>b[0]) continue;
                const double t=(point[1]-a[0])/(b[0]-a[0]);
                const double missing=std::max(0.,std::lerp(a[1],b[1],t)-side*point[0]);
                point[0]+=side*missing*ease(double(k)/3.)*ease(double(half-k)/2.);
                break;
            }
        }
    }
}

// Continue the tangent of the painted forehead around each temple. The
// frontal vertices fix the drawing; the existing posterior vertices sample
// the bend, with extra resolution wherever the tangent turns fastest.
void roundTempleJoin(std::vector<Point3>& mesh,const FacialFeatures& features) {
    constexpr auto rim=reference::faceColumns-1;
    constexpr std::size_t span=(columns-rim)/3;
    static_assert(span>=3);
    const double noseY=mesh[nasalBase*columns+middle][1];
    double eyeY=mesh[nasalTop*columns+middle][1];
    for (const auto& eye : features.eyeBounds) eyeY=std::min(eyeY,.5*(eye[1]+eye[3]));
    if (eyeY>=noseY) return;
    const auto angle=[](double x,double z,double u,double w) {
        return std::atan2(std::abs(x*w-z*u),x*u+z*w);
    };
    for (const int side : {-1,1}) {
        const auto col=[&](int k) {return side>0 ? int(rim)+k : (int(columns)-k)%int(columns);};
        for (std::size_t row=reference::faceFirst;row<nasalBase;++row) {
            const auto at=[&](int k)->Point3& {return mesh[row*columns+col(k)];};
            const auto start=at(0), end=at(span);
            Point3 u,v,next;
            for (std::size_t d=0;d<3;++d) {
                u[d]=start[d]-at(-1)[d];
                v[d]=at(span+1)[d]-end[d];
                next[d]=at(1)[d]-start[d];
            }
            const double kink=angle(u[0],u[2],next[0],next[2]);
            const double degrees=180./std::numbers::pi;
            const double weight=ease((kink*degrees-12.)/26.)*(1.-ease((start[1]-eyeY)/(noseY-eyeY)));
            const double uLength=std::hypot(u[0],u[2]),vLength=std::hypot(v[0],v[2]);
            if (weight<=0. || std::min(uLength,vLength)<1e-7) continue;
            const double handle=.22*std::hypot(end[0]-start[0],end[2]-start[2]);
            Point3 a,b;
            for (std::size_t d=0;d<3;++d) {
                a[d]=start[d]+u[d]*handle/uLength;
                b[d]=end[d]-v[d]*handle/vLength;
            }
            constexpr std::size_t samples=32;
            std::array<double,samples+1> length{},turn{},progress{};
            auto previous=u;
            for (auto& coord : previous) coord*=handle/uLength;
            for (std::size_t i=1;i<=samples;++i) {
                const double t=double(i)/samples,s=1.-t;
                Point3 tangent;
                for (std::size_t d=0;d<3;++d)
                    tangent[d]=(a[d]-start[d])*s*s+(b[d]-a[d])*2.*s*t+(end[d]-b[d])*t*t;
                length[i]=length[i-1]+std::hypot(tangent[0],tangent[2])+std::hypot(previous[0],previous[2]);
                turn[i]=turn[i-1]+angle(previous[0],previous[2],tangent[0],tangent[2]);
                previous=tangent;
            }
            if (length.back()<1e-7 || turn.back()<1e-7) continue;
            for (std::size_t i=1;i<=samples;++i)
                progress[i]=.25*length[i]/length.back()+.75*turn[i]/turn.back();
            for (std::size_t k=1;k<span;++k) {
                const double fraction=double(k)/span;
                const auto i=std::lower_bound(progress.begin()+1,progress.end(),fraction)-progress.begin();
                const double t=(i-1+(fraction-progress[i-1])/(progress[i]-progress[i-1]))/samples,s=1.-t;
                auto& vertex=at(k);
                for (std::size_t d=0;d<3;++d) {
                    const double point=start[d]*s*s*s+3.*a[d]*s*s*t+3.*b[d]*s*t*t+end[d]*t*t*t;
                    vertex[d]=std::lerp(vertex[d],point,weight);
                }
            }
        }
    }
}

// Carry the depth of the cheek into the retracted chin along the painted
// rim. Blending by distance to the midline in world units pinches this
// transition where the artwork rapidly narrows near the tip.
void fairCheekRims(std::vector<Point3>& mesh, std::span<const EyePatch> eyes) {
    constexpr auto last=reference::faceLast;
    constexpr auto right=reference::faceColumns-1;
    for (const std::size_t rim : {std::size_t{0},right}) {
        const auto at=[&](std::size_t row) -> const Point3& {return mesh[row*columns+rim];};
        std::size_t start=nasalTop;
        for (std::size_t r=reference::faceFirst;r<nasalTop;++r) {
            if (at(r)[2]<at(start)[2]) start=r;
        }
        std::array<double,last+1> depth{},baseWeight{};
        for (std::size_t r=start-1;r<=last;++r) {
            const auto p=at(r);
            depth[r]=p[2];
            baseWeight[r]=1.;
            for (const auto& eye : eyes) {
                const auto uv=eye.coordinates({p[0],p[1]});
                const double weight=eye.weight(uv);
                baseWeight[r]*=1.-weight;
                depth[r]=std::lerp(depth[r],eye.depth(uv),weight);
            }
            // Start below the fitted socket. Otherwise its blend can undo
            // part of the cheek correction and introduce a second crease.
            if (baseWeight[r]<.90) start=std::max(start,r+1);
        }
        if (start+1>=last) continue;
        std::array<double,last+1> arc{};
        for (std::size_t r=start+1;r<=last;++r)
            arc[r]=arc[r-1]+std::hypot(at(r)[0]-at(r-1)[0],at(r)[1]-at(r-1)[1]);
        if (arc[last]<=1e-8) continue;
        const double span=depth[last]-depth[start];
        const double entryLength=std::hypot(at(start)[0]-at(start-1)[0],at(start)[1]-at(start-1)[1]);
        const double tangent=entryLength>1e-8 && std::abs(span)>1e-8 ?
            std::clamp((depth[start]-depth[start-1])*arc[last]/(entryLength*span),0.,3.) : 0.;
        for (std::size_t r=start+1;r<last;++r) {
            const double t=arc[r]/arc[last];
            const double profile=t*t*(3.-2.*t)+tangent*t*(1.-t)*(1.-t);
            const double change=(depth[start]+span*profile-depth[r])/baseWeight[r];
            // Transport the correction across the cheek and its return onto
            // the cranium. The midline and the opposite side carry no weight.
            for (std::size_t c=0;c<columns;++c) {
                const bool front=c<=right;
                const double steps=front ? std::abs(double(c)-double(rim)) :
                    double(rim==0 ? columns-c : c-right);
                const double weight=1.-ease(steps/(front ? double(middle) : (columns-right)*.5));
                mesh[r*columns+c][2]+=weight*change;
            }
        }
    }
}
}

void fitFacialRelief(Fit& surface,const Frame& frame,const FacialFeatures& features,double mouth) {
    auto& mesh=surface.mesh;
    roundForehead(mesh,features);
    const auto center=[&](std::size_t row){return mesh[row*columns+middle];};
    const auto [xmin,xmax]=std::ranges::minmax_element(mesh,{},[](Point3 p){return p[0];});
    const auto [zmin,zmax]=std::ranges::minmax_element(mesh,{},[](Point3 p){return p[2];});
    const double width=(*xmax)[0]-(*xmin)[0], originZ=std::midpoint((*zmin)[2],(*zmax)[2]);
    const auto nose=center(nasalTop+2), chin=center(reference::faceLast);
    const double bridge=center(26)[1], cap=center(nasalTop)[1], base=center(nasalBase)[1];
    if (!(width>0. && bridge<cap && cap<base && base<mouth && mouth<chin[1])) return;
    for (auto& p : mesh) {
        const double x=(p[0]-nose[0])/width, z=(p[2]-originZ)/width;
        const double front=ease((z-.08)/.24), midline=1.-ease((std::abs(x)-.095)/.215);
        const double upper=ease((p[1]-bridge)/(cap-bridge));
        const double subnasal=ease((p[1]-base)/(mouth-base)), lower=ease((p[1]-mouth)/(chin[1]-mouth));
        const double retreat=(.038-.009*subnasal-.009*lower)*midline*front*upper;
        // The additional retrusion spans the whole lower profile. The lips
        // inherit their share from their measured height between nose and chin.
        const double lowerProfile=ease((p[1]-base)/(chin[1]-base));
        const double jaw=(.015*lower+.025*lowerProfile)*ease((z-retreat-.06)/.22)*
            (1.-ease((std::abs(p[0]-chin[0])/width-.10)/.28));
        p[2]-=width*(retreat+jaw);
    }
    fairBridge(mesh);

    // Fit each painted aperture in its own normalized chart. Fit both to the
    // same input before moving any mesh points, including the temple seam.
    for (const auto& bounds : features.eyeBounds) {
        const Point2 center{std::midpoint(bounds[0],bounds[2]),std::midpoint(bounds[1],bounds[3])+.012*width};
        const double rx=std::max(.083*width,.58*(bounds[2]-bounds[0]));
        const double ry=std::max(.067*width,.68*(bounds[3]-bounds[1]));
        EyePatch eye{center,{1./rx,0.},{0.,1./ry},{}};
        linear::RigMatrix matrix,rhs;
        double support=0.;
        for (std::size_t r=14;r<36;++r) for (std::size_t c=0;c<reference::faceColumns;++c) {
            const auto p=mesh[r*columns+c];
            const auto uv=eye.coordinates({p[0],p[1]});
            const double u=uv[0],v=uv[1];
            const double w=std::exp(-.5*(u*u+v*v));
            support+=w*w;
            matrix.append(linear::RigRow{w,w*u,w*v,w*u*u,w*u*v,w*v*v});
            rhs.append(linear::RigRow{w*(p[2]-originZ)});
        }
        if (support<1.) continue;
        // Keep a nearly collinear aperture from destabilizing the rest of the head.
        for (std::size_t i=0;i<6;++i) {
            linear::RigRow anchor;
            anchor.resize(6,0.);
            anchor[i]=1e-6;
            matrix.append(anchor);
            rhs.append(linear::RigRow{0.});
        }
        const auto fit=linear::ngRigLeastSquares(matrix,rhs);
        for (std::size_t i=0;i<6;++i) eye.coefficients[i]=fit[i][0];
        eye.coefficients[0]+=originZ;
        surface.eyes.push_back(eye);
    }
    fairCheekRims(mesh,surface.eyes);
    fairTemples(mesh,surface.eyes);
    supportCranium(mesh);
    roundTempleJoin(mesh,features);
    if (surface.eyes.empty()) return;
    surface.eyeBaseDepths.reserve(mesh.size());
    for (const auto p : mesh) surface.eyeBaseDepths.push_back(p[2]);
    for (std::size_t r=reference::faceFirst;r<=reference::faceLast;++r) for (std::size_t c=0;c<reference::faceColumns;++c) {
        auto& p=mesh[r*columns+c];
        for (const auto& eye : surface.eyes) {
            const auto uv=eye.coordinates({p[0],p[1]});
            p[2]=std::lerp(p[2],eye.depth(uv),eye.weight(uv));
        }
    }
    for (auto& eye : surface.eyes) {
        const auto p=frame.model({eye.center[0],eye.center[1],0.});
        eye.center={p[0],p[1]};
        for (std::size_t i=0;i<2;++i) {
            // Store covectors taking model XY back into normalized eye coordinates.
            const auto axis=i==0 ? frame.tangent : frame.normal;
            auto& vector=i==0 ? eye.horizontal : eye.vertical;
            const double scale=vector[i];
            vector={scale*axis[0],scale*axis[1]};
        }
    }
}
}
