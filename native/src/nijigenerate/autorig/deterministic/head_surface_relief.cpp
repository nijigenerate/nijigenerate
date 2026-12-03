#include "detail/head_surface_fit.hpp"
#include "linear.hpp"

namespace nijigenerate::autorig::deterministic::head_surface {
namespace {
constexpr auto columns=reference::columns;
constexpr auto middle=reference::faceColumns/2;
constexpr std::size_t nasalTop=30, nasalBase=33;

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
