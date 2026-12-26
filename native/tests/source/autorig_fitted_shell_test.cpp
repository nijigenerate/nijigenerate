#include <nijigenerate/autorig/deterministic/fitted_shell.hpp>
#include <nijigenerate/autorig/deterministic/detail/outline_curves.hpp>
#include <iostream>

using namespace nijigenerate::autorig::deterministic::native_detail::shell;

// Turn the back of a notched sheet sideways. No vertex moves vertically,
// but the projected lower edge now covers the notch in the front panel.
static bool checkExposure(bool rotate) {
    using nijigenerate::autorig::fit3d::Triangle;
    const auto xy=[&](double x,double y) { return rotate ? XY{-y,x} : XY{x,y}; };
    std::vector<XY> flat,turned;
    std::vector<Triangle> faces;
    for (int layer=0;layer<2;++layer) {
        for (int j=0;j<Profile::count;++j) {
            const double x=double(j)/(Profile::count-1);
            const double s=layer ? x+.2*std::min(x/.3,(1.-x)/.7) : x;
            for (double y : {0.,60.+std::min(18.,100.*std::abs(x-.5))}) {
                flat.push_back(xy(100.*x,y));
                turned.push_back(xy(100.*s,y));
            }
            if (!j) continue;
            const auto a=static_cast<std::uint32_t>(flat.size()-4);
            if (!layer) {
                faces.push_back({a,a+1,a+2});
                faces.push_back({a+1,a+3,a+2});
            } else {
                faces.push_back({a,a+2,a+1});
                faces.push_back({a+1,a+2,a+3});
            }
        }
    }
    const Profile rest(flat,faces),pose(turned,faces,flat),ink(flat),stationary(flat,{},flat);
    const auto at=xy(50.,60.);
    const auto delta=Correction(rest,pose,ink,stationary).delta(at);
    if ((rotate ? -delta[0] : delta[1])<12.) return false;
    if (Correction(rest,pose,rest,pose).delta(at)!=XY{}) return false;
    // The same sideways motion of a single visible panel must not pull
    // its hem vertically when there is no newly exposed surface.
    const auto count=flat.size()/2;
    const auto panel=std::span<const XY>(flat).subspan(count);
    const auto moved=std::span<const XY>(turned).subspan(count);
    const auto front=std::span<const Triangle>(faces).first(faces.size()/2);
    const auto slide=Correction(Profile(panel,front),Profile(moved,front,panel),
        Profile(panel),Profile(panel,{},panel)).delta(at);
    return std::abs(slide[rotate ? 0 : 1])<1.e-8;
}

static bool checkOutlineCurves() {
    namespace outline = nijigenerate::autorig::deterministic::native_detail::outline;
    // An asymmetric raster traversal must produce the same ordered knots
    // on both sides of a symmetric V, even after a fractional translation.
    std::vector<outline::Pixel> pixels;
    for (int x=-20;x<=20;++x) {
        for (int y=0;y<=15+std::abs(x)/2;++y)
            pixels.push_back({{x+.25,y-.75},false});
    }
    const auto first=outline::curves(pixels,1.,3.);
    std::reverse(pixels.begin(),pixels.end());
    for (auto& p : pixels) { p.position[0]+=4.5; p.position[1]-=2.25; }
    const auto second=outline::curves(pixels,1.,3.);
    if (first.empty() || first.size()!=second.size()) return false;
    outline::Rim rim;
    for (std::size_t i=0;i<first.size();++i) {
        const auto& [p,n]=first[i];
        if (second[i].normal!=n || std::abs(second[i].point[0]-p[0]-4.5)>1.e-9 ||
            std::abs(second[i].point[1]-p[1]+2.25)>1.e-9) return false;
        if (n[1]>0.) rim.y.append(p,1.,7.,4.);
        if (n[0]>0.) rim.x.append(p,1.,7.,12.);
    }
    const std::array<XY,4> pairs{{{25.,0.},{20.,0.},{25.,30.},{20.,35.}}};
    const outline::ProjectedRows rows(pairs,2.,rim);
    const auto l=rim.offset({-15.75,22.25},{-15.75,22.25});
    const auto r=rim.offset({16.25,22.25},{16.25,22.25});
    if (l[1]<=0. || std::abs(l[1]-r[1])>1.e-9 || r[0]<=0. || r[0]>8.75) return false;
    if (rows.exposure({20.,35.},1.,10.)!=0. || rows.exposure({20.,0.},1.,10.)>7.) return false;
    if (rows.exposure({20.,0.},1.,-1.)!=0.) return false;
    // A back sheet exposed through just one slope must not introduce a
    // step between the slopes. A gap separates the second, untouched notch.
    outline::Field field;
    std::vector<outline::HemPoint> curve;
    for (const double x : {0.,1.,2.,3.,4.,8.,9.,10.}) {
        const auto y=x<5. ? std::abs(x-2.) : std::abs(x-9.);
        curve.push_back({curve.size(),x,y,x==1. ? 1. : 0.});
        field.append({x,y},1.,2.,0.);
    }
    outline::coverNotches(curve,1.,1.,field);
    const auto& samples=field.samples;
    if (samples[0].delta!=0. || samples[4].delta!=0. || samples[6].delta!=0.) return false;
    if (samples[1].delta<=0. || samples[1].delta!=samples[3].delta ||
        samples[2].delta!=2.*samples[1].delta) return false;
    const std::array<outline::Pixel,3> cut{{{{0.,0.},false},{{1.,0.},false},{{2.,0.},true}}};
    for (const auto& knot : outline::curves(cut,1.,1.))
        if (knot.normal[0]>0.) return false;
    // The right tip extends one row below the left tip. It must not pull
    // the left side across the notch when the back sheet becomes visible.
    std::vector<outline::Pixel> tips;
    for (int y=0;y<4;++y) {
        tips.push_back({{-10.,double(y)},false});
        tips.push_back({{10.,double(y)},false});
    }
    tips.push_back({{10.,4.},false});
    bool found=false;
    for (const auto& knot : outline::curves(tips,1.,1.)) {
        if (knot.normal[0]<0. && knot.point[0]>0.) return false;
        if (knot.normal[0]>0. && knot.point[1]==4.) found=true;
    }
    if (!found) return false;
    return true;
}

static bool checkPairedProjection() {
    namespace outline = nijigenerate::autorig::deterministic::native_detail::outline;
    std::vector<XY> rest{{-1.,0.},{0.,-1.},{1.,0.}};
    std::vector<outline::Section> sections;
    std::vector<XY> pairs;
    for (const auto p : rest) {
        const auto start=pairs.size();
        pairs.push_back({p[0],p[1]+2.});
        pairs.push_back(p);
        sections.push_back({p,{0.,1.},1.,start,pairs.size(),Face{0,1,2},{0.,1.,0.}});
    }
    const auto rim=outline::project(sections,pairs,1.,rest,rest);
    const auto left=rim.offset(rest.front(),rest.front());
    const auto right=rim.offset(rest.back(),rest.back());
    if (left[0]!=0. || left[1]<=0. || left!=right) return false;
    // The same translation on both faces has already been inherited.
    auto moved=rest;
    for (std::size_t i=0;i<moved.size();++i) moved[i]=pairs[i*2+1]=pairs[i*2];
    const auto inherited=outline::project(sections,pairs,1.,rest,moved);
    for (std::size_t i=0;i<moved.size();++i)
        if (inherited.offset(rest[i],moved[i])!=XY{}) return false;
    return true;
}

int main() {
    if (!checkOutlineCurves()) return 12;
    if (!checkPairedProjection()) return 13;
    if (!checkExposure(false) || !checkExposure(true)) return 7;
    // An inset on a shared garment contributes its artwork to the outer
    // sheet. Keep equal, intersecting and non-costume masks independent.
    const std::vector<OutlineMask> masks{
        {true,false,{13,17,29}}, {false,true,{13,17}}, {false,true,{13,29,31}},
        {false,true,{13,17,29}}, {false,false,{13}}};
    std::vector<std::size_t> key{1,0,2,3,4};
    selectOutlineSurfaces(key,masks);
    if (key!=std::vector<std::size_t>{0,2,3,4}) return 8;
    key={1,2};
    selectOutlineSurfaces(key,masks);
    if (key!=std::vector<std::size_t>{1,2}) return 9;
    std::vector<XY> border;
    for (int j=0;j<Profile::count;++j) {
        const double t=double(j),end=double(Profile::count-1);
        border.insert(border.end(),{{0.,t},{end,t},{t,0.},{t,end}});
    }
    const Profile sheet(border);
    if (!sheet.matchesRim(sheet) || sheet.matchesRim(Profile{})) return 10;
    for (auto& p : border) p[1]+=2.;
    if (sheet.matchesRim(Profile(border))) return 11;
    // Two panels share one waist. Their interior cut is not a silhouette.
    std::vector<XY> model,turned,ink,inherited;
    for (int j=0;j<Profile::count;++j) {
        const auto t=double(j)/(Profile::count-1);
        const auto x=10.+std::abs(t-.5)*10.;
        for (const double side : {-1.,1.}) {
            model.push_back({side*x,t*100.});
            turned.push_back({side*x+2.,t*100.});
            ink.push_back({side*(x-1.),t*100.});
            inherited.push_back({side*(x-1.)-1.,t*100.});
        }
        // A rear point inside the rest silhouette emerges at the waist.
        model.push_back({x-2.,t*100.});
        turned.push_back({x+2.+std::max(0.,3.-std::abs(t-.5)*15.),t*100.});
        ink.push_back({0.,t*100.});
        inherited.push_back({-1.,t*100.});
    }
    const Profile rest(model),pose(turned,{},model),paint(ink),grid(inherited,{},ink);
    const Correction correction(rest,pose,paint,grid);
    const auto right=correction.delta({8.,50.}),left=correction.delta({-10.,50.});
    if (right[0]<5.5 || std::abs(left[0]-3.)>.01 || right[1]!=0.) return 1;
    if (Correction(rest,rest,paint,paint).delta({9.,50.})!=XY{}) return 2;
    // Already aligned artwork must not receive the rear displacement twice.
    if (Correction(rest,pose,rest,pose).delta({15.,50.})!=XY{}) return 3;

    const std::vector<XY> triangle{{0.,0.},{1.,0.},{0.,1.}};
    const std::vector<Face> faces{{0,1,2}};
    const std::vector<bool> pinned{true,false,false};
    std::vector<std::vector<XY>> keys(4,triangle);
    keys[1]=keys[3]={{0.,0.},{-2.,0.},{0.,-.5}};
    protectInterpolation(triangle,faces,pinned,2,2,0,keys,
        [&](unsigned,std::size_t v) { return triangle[v]; });
    if (keys[0]!=triangle) return 4;
    for (const auto& mesh : keys) if (mesh.front()!=triangle.front()) return 5;
    for (int x=0;x<=4;++x) for (int y=0;y<=4;++y) {
        const auto at=[&](unsigned vertex,unsigned d) {
            return std::lerp(std::lerp(keys[0][vertex][d],keys[1][vertex][d],y*.25),
                std::lerp(keys[2][vertex][d],keys[3][vertex][d],y*.25),x*.25);
        };
        if (at(1,0)*at(2,1)<=at(1,1)*at(2,0)) return 6;
    }
    std::cout<<"Body outline checks passed\n";
}
