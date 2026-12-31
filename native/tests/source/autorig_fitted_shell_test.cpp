#include <nijigenerate/autorig/deterministic/fitted_shell.hpp>
#include <nijigenerate/autorig/deterministic/detail/welding_outer_rim.hpp>
#include <nijigenerate/autorig/deterministic/detail/outline_curves.hpp>
#include <nijigenerate/autorig/fit3d/layer_clearance.hpp>
#include <iostream>
#include <limits>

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
    for (std::size_t i=0;i<first.size();++i) {
        const auto& [p,n]=first[i];
        if (second[i].normal!=n || std::abs(second[i].point[0]-p[0]-4.5)>1.e-9 ||
            std::abs(second[i].point[1]-p[1]+2.25)>1.e-9) return false;
    }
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

static bool checkSideProjection() {
    namespace outline = nijigenerate::autorig::deterministic::native_detail::outline;
    using namespace nijigenerate::autorig::fit3d;
    // Front, side, then a return fold. The last panel must never be reached
    // by searching for the largest projected X along the entire section.
    std::vector<XYZ> vertices;
    std::vector<Triangle> faces;
    for (const XY p : std::array<XY,5>{{{0.,5.},{10.,2.},{9.,-2.},{5.,-3.},{0.,-30.}}}) {
        const auto j=static_cast<std::uint32_t>(vertices.size());
        vertices.push_back({p[0],-2.,p[1]});
        vertices.push_back({p[0],2.,p[1]});
        if (j) {
            faces.push_back({j-2,j,j-1});
            faces.push_back({j,j+1,j-1});
        }
    }
    for (const auto sign : {1.,-1.}) {
        auto points=vertices;
        for (auto& p : points) p[0]*=sign;
        const outline::SideCuts cut(points,faces);
        const auto path=cut.trace({10.*sign,0.},sign,.1);
        if (path.size()<9 || !cut.trace({0.,0.},sign,.1).empty()) return false;
        const auto projected=[&](double turn) {
            std::vector<XY> posed;
            for (const auto& p : path) posed.push_back({p[0]-turn*sign*p[2],p[1]});
            return posed;
        };
        const auto pose=projected(1.);
        const XY anchor{8.*sign,0.};
        if (outline::exposure(projected(0.),sign,anchor,1.)!=0. ||
            outline::exposure(projected(-1.),sign,anchor,1.)!=0.) return false;
        if (std::abs(outline::exposure(pose,sign,anchor,1.)-3.)>1.e-6) return false;
        // A lagging grid must not add the front sheet's displacement to the visible strip.
        if (std::abs(outline::exposure(pose,sign,{-80.*sign,0.},1.)-3.)>1.e-6) return false;
        if (outline::exposure(pose,sign,{12.*sign,0.},1.)!=0.) return false;
        auto folded=pose;
        folded[5][1]=-1.;
        if (outline::exposure(folded,sign,anchor,1.)!=0.) return false;
        // A detached back sheet at the exact same XYZ is not a continuation.
        auto detached=points;
        auto split=faces;
        detached.push_back(points[2]);
        detached.push_back(points[3]);
        for (std::size_t i=2;i<split.size();++i) for (auto& v : split[i])
            if (v==2 || v==3) v+=8;
        if (!outline::SideCuts(detached,split).trace({10.*sign,0.},sign,.1).empty()) return false;
        // A second panel ends partway down the first. Both exposed rims
        // must be selectable above that end, with no change to the first below it.
        auto panels=points;
        auto combined=faces;
        for (auto p : points) {
            p[0]+=30.*sign;
            p[1]-=1.;
            panels.push_back(p);
        }
        for (auto triangle : faces) {
            for (auto& v : triangle) v+=static_cast<std::uint32_t>(points.size());
            combined.push_back(triangle);
        }
        const outline::SideCuts separate(panels,combined);
        for (const auto y : {0.,1.5}) {
            const auto local=separate.trace({10.*sign,y},sign,.1);
            if (local.empty() || local[1][0]!=10.*sign) return false;
        }
        const auto outer=separate.trace({40.*sign,0.},sign,.1);
        if (outer.empty() || outer[1][0]!=40.*sign || !separate.trace({20.*sign,0.},sign,.1).empty())
            return false;
        // An overlap has only one visible outer boundary, not a rim at every local maximum.
        for (std::size_t i=points.size();i<panels.size();++i) panels[i][0]-=25.*sign;
        const outline::SideCuts overlap(panels,combined);
        if (!overlap.trace({10.*sign,0.},sign,.1).empty() || overlap.trace({15.*sign,0.},sign,.1).empty())
            return false;
    }
    // A nearly horizontal return from the hem to the inner lining is not a side.
    for (std::size_t i=0;i<vertices.size();++i) vertices[i][0]+=4.*vertices[i][1];
    if (!outline::SideCuts(vertices,faces).trace({10.,0.},1.,.1).empty()) return false;
    return true;
}

static bool checkSideSupport() {
    namespace outline = nijigenerate::autorig::deterministic::native_detail::outline;
    const std::array<std::size_t,1> sheet{7},other{8};
    const std::vector<XY> rest{{10.,0.},{0.,1.},{0.,-1.}};
    const std::vector<XY> path{{0.,0.},{10.,0.},{5.,1.},{10.,0.},{14.,0.},{12.,1.}};
    const outline::Section s{{10.,0.},{1.,0.},8.,0,path.size(),Face{0,1,2},{1.,0.,0.},7};
    const std::array<outline::Section,1> sections{s};
    auto rim=outline::project(sections,path,1.,1.,rest,rest);
    if (rim.offset({10.,0.},sheet)!=XY{4.,0.} || rim.offset({10.,0.},other)!=XY{} ||
        rim.offset({0.,0.},sheet)!=XY{} || rim.offset({10.,5.},sheet)!=XY{}) return false;
    // A wide exposed strip must move the rim to the new silhouette. The
    // unexpanded band would have clipped the displacement at four units.
    auto wide=path;
    wide[4][0]=19.;
    const auto spread=outline::project(sections,wide,1.,1.,rest,rest);
    if (spread.offset({10.,0.},sheet)!=XY{9.,0.} || spread.offset({0.,0.},sheet)[0]<=0. ||
        spread.offset({-10.,0.},sheet)!=XY{} || spread.offset({10.,0.},other)!=XY{}) return false;
    // Rest-space sampling survives reordered vertices and extends the front
    // through a newly inserted point without sampling the lining.
    const std::array<double,6> chart{5.,0.,6.,-5.,0.,2.};
    const std::array<XY,3> points{{{-5.,0.},{0.,0.},{5.,0.}}};
    const auto mounted=outline::frontSamples(points,chart);
    if (mounted.size()!=points.size() || mounted[0][2]!=2. || mounted[2][2]!=6. ||
        std::abs(mounted[1][2]-4.)>1.e-8 || !outline::frontSamples(points,{}).empty()) return false;
    auto inherited=rest;
    inherited[0][0]+=3.;
    const auto partial=outline::project(sections,path,1.,1.,rest,inherited);
    if (partial.offset({10.,0.},sheet)!=XY{1.,0.}) return false;
    inherited[0][0]+=1.;
    if (!outline::project(sections,path,1.,1.,rest,inherited).samples.empty()) return false;
    auto hem=sections;
    hem[0].normal={0.,1.};
    return outline::project(hem,path,1.,1.,rest,rest).samples.empty();
}

static bool checkLayerClearance() {
    using nijigenerate::autorig::fit3d::detail::fitDepthLayer;
    constexpr double inf=std::numeric_limits<double>::infinity();
    const std::array<std::size_t,2> shape{7,3};
    std::vector<double> depth(21),low(21,-inf),high(21,inf);
    for (std::size_t i=0;i<depth.size();++i) depth[i]=(i%7==4) ? -inf : double(i*i);
    // An already separated surface must keep its original slope and depth.
    low[8]=depth[8]-60.;
    if (fitDepthLayer(depth,low,high,shape)!=std::vector<double>(21)) return false;

    // Smooth a contact on the first panel without crossing an empty column.
    low[8]=depth[8]+8.;
    const auto front=fitDepthLayer(depth,low,high,shape);
    if (front[8]!=8. || !(front[8]>front[9] && front[9]>front[10] && front[10]>0.)) return false;
    for (std::size_t i=0;i<front.size();++i) if (i%7>4 && front[i]!=0.) return false;

    // The same constraint on the other side gives the opposite displacement.
    low[8]=-inf;
    high[8]=depth[8]-8.;
    const auto back=fitDepthLayer(depth,low,high,shape);
    for (std::size_t i=0;i<front.size();++i) if (std::abs(front[i]+back[i])>1.e-6) return false;
    low[9]=depth[9]-1.;
    const auto bounded=fitDepthLayer(depth,low,high,shape);
    return bounded[8]==-8. && bounded[9]==-1.;
}

// A narrow strip joins the driver on its first row. A disjoint strip has
// the same coordinates, but must not receive any motion through proximity.
static bool checkWeldTransition() {
    std::vector<XY> rest;
    std::vector<Face> faces;
    for (int layer=0;layer<2;++layer) for (int y=0;y<=6;++y) {
        const auto i=rest.size();
        rest.push_back({0.,double(y)});
        rest.push_back({1.,double(y)});
        if (!y) continue;
        faces.push_back({i-2,i-1,i});
        faces.push_back({i-1,i+1,i});
    }
    std::vector<bool> fixed(rest.size());
    fixed[0]=fixed[1]=true;
    WeldTransition surface(rest,faces,fixed,fixed,4.);
    auto pose=rest;
    if (surface.apply(rest,pose) || pose!=rest) return false;
    for (double dx : {-.75,.75,1.5}) {
        pose=rest;
        pose[0][0]+=dx;
        pose[1][0]+=dx;
        if (!surface.apply(rest,pose)) return false;
        if (pose[0][0]!=dx || pose[1][0]!=dx+1.) return false;
        for (std::size_t i=2;i<8;++i) {
            const auto now=(pose[i][0]-rest[i][0])/dx;
            const auto last=(pose[i-2][0]-rest[i-2][0])/dx;
            if (now<=0. || now>=last || pose[i][1]!=rest[i][1]) return false;
        }
        for (std::size_t i=8;i<rest.size();++i) if (pose[i]!=rest[i]) return false;
    }
    // A garment keeps its own curvature while following the added motion.
    auto curved=rest;
    curved[4][1]+=.25;
    pose=curved;
    for (std::size_t i=0;i<2;++i) pose[i][0]+=.5;
    if (!surface.apply(curved,pose,true) || pose[4][0]<=curved[4][0]) return false;
    for (std::size_t i=0;i<pose.size();++i) if (pose[i][1]!=curved[i][1]) return false;
    // Complete overlap has anchors but no free rim to solve.
    const std::vector<bool> all(rest.size(),true);
    WeldTransition covered(rest,faces,all,all,4.);
    const auto joined=pose;
    if (!covered.apply(curved,pose,true) || pose!=joined) return false;
    // A thin fold with an inset vertex gives asymmetric mean value weights.
    // A single moving anchor bounds the displacement of the entire patch.
    const std::vector<XY> fold{{0.,-20.},{0.,20.},{-.25,0.},{-2.,0.},
        {-2.5,-40.},{-2.5,40.},{20.,0.}};
    const std::vector<Face> strip{{0,2,3},{0,3,4},{0,1,2},{0,6,1},{3,2,1},{3,1,5}};
    std::vector<bool> seam(fold.size());
    seam[4]=true;
    WeldTransition narrow(fold,strip,seam,seam,130.);
    auto bent=fold;
    bent[4][0]+=1.;
    if (!narrow.apply(fold,bent,true) || bent[4][0]!=fold[4][0]+1.) return false;
    for (std::size_t i=0;i<fold.size();++i) {
        const auto dx=bent[i][0]-fold[i][0];
        if (!(dx>0. && dx<=1.) || bent[i][1]!=fold[i][1]) return false;
    }
    return true;
}

// The driver moves the first edge of a strip. Returning one free vertex to
// the inherited grid can fold its neighbours even if that face looks valid.
static bool checkWeldedInterpolation() {
    std::vector<XY> rest;
    std::vector<Face> faces;
    for (unsigned x=0;x<=14;++x) {
        const auto i=rest.size();
        rest.push_back({double(x),0.});
        rest.push_back({double(x),.25});
        if (!i) continue;
        faces.push_back({i-2,i,i-1});
        faces.push_back({i-1,i,i+1});
    }
    std::vector<bool> pinned(rest.size());
    pinned[0]=pinned[1]=true;
    std::vector<std::vector<XY>> inherited(4,rest);
    for (unsigned k : {2u,3u}) inherited[k][0][0]=inherited[k][1][0]=7.;
    auto keys=inherited;
    for (unsigned k : {2u,3u}) for (std::size_t i=2;i<6;++i)
        keys[k][i][0]+=7.*(1.-double(i/2)/3.);
    protectInterpolation(rest,faces,pinned,2,2,0,keys,
        [&](unsigned k,std::size_t v) { return inherited[k][v]; },true);
    if (keys[0]!=rest) return false;
    for (unsigned k=0;k<4;++k) for (unsigned v=0;v<2;++v)
        if (keys[k][v]!=inherited[k][v]) return false;
    for (unsigned i=0;i<=32;++i) for (unsigned j=0;j<=32;++j) {
        const auto at=[&](std::size_t v) {
            XY point{};
            for (unsigned d=0;d<2;++d)
                point[d]=std::lerp(std::lerp(keys[0][v][d],keys[1][v][d],j/32.),
                    std::lerp(keys[2][v][d],keys[3][v][d],j/32.),i/32.);
            return point;
        };
        for (const auto& face : faces) {
            const auto a=at(face[0]),b=at(face[1]),c=at(face[2]);
            if (!((b[0]-a[0])*(c[1]-a[1])>(b[1]-a[1])*(c[0]-a[0]))) return false;
        }
    }
    return true;
}

// Only one driver compresses the strip. Expanding both joins would let a
// local fold change a perfectly valid shoulder on the opposite side.
static bool checkIndependentWeldRanges() {
    std::vector<XY> rest;
    std::vector<Face> faces;
    for (unsigned x=0;x<=16;++x) {
        const auto i=rest.size();
        rest.push_back({double(x),0.});
        rest.push_back({double(x),2.});
        if (!i) continue;
        faces.push_back({i-2,i,i-1});
        faces.push_back({i-1,i,i+1});
    }
    std::vector<bool> pinned(rest.size());
    std::map<std::uint32_t,std::vector<bool>> joins{{71,pinned},{91,pinned}};
    for (unsigned i : {0u,1u}) {
        pinned[i]=joins[71][i]=true;
        pinned[32+i]=joins[91][32+i]=true;
    }
    for (const auto moving : {71u,91u}) {
        auto pose=rest;
        for (std::size_t i=0;i<rest.size();++i) if (joins.at(moving)[i])
            pose[i][0]+=moving==71u ? 2. : -2.;
        const WeldPose key{rest,pose,{}};
        const std::vector<WeldPose> trials{{{},rest,{}},key,key,key};
        WeldTransitions fit;
        fit.fit(rest,faces,pinned,joins,trials,2,2);
        if (fit.ranges.size()!=2) return false;
        for (const auto& r : fit.ranges) {
            if (r.after || r.selected>8.) return false;
            if (r.driver==moving) {
                if (!r.before || r.selected<=r.initial || r.attempts<2) return false;
            } else if (r.before || r.selected!=r.initial || r.attempts!=1) return false;
        }
        const auto expected=pose;
        if (!fit.apply(rest,pose)) return false;
        for (std::size_t i=0;i<rest.size();++i)
            if ((pinned[i] || rest[i][0]==8.) && pose[i]!=expected[i]) return false;

        // Extending the upper edge cannot reduce the space available for
        // the opposite end of this same join. Both sets of pins stay exact.
        auto outline=std::vector<bool>(rest.size());
        auto fixed=pinned;
        auto extended=expected;
        for (unsigned x=1;x<=3;++x) {
            const auto i=moving==71u ? 2*x : 32-2*x;
            outline[i]=fixed[i]=true;
            extended[i][1]-=.25*x;
        }
        const WeldPose extra{rest,extended,{}};
        const std::vector<WeldPose> poses{{{},rest,{}},extra,extra,extra};
        WeldTransitions continued;
        continued.fit(rest,faces,fixed,joins,poses,2,2,outline);
        if (continued.rim.size()!=3 || continued.rimReach!=3. || continued.ranges.size()!=2) return false;
        for (const auto& r : continued.ranges) if (r.limit!=8.) return false;
        const auto anchors=extended;
        if (!continued.apply(rest,extended)) return false;
        for (std::size_t i=0;i<rest.size();++i)
            if ((fixed[i] || rest[i][0]==8.) && extended[i]!=anchors[i]) return false;
    }
    return true;
}

static bool checkOuterWeldRim() {
    using nijigenerate::autorig::deterministic::native_detail::seam_detail::outerShoulderRim;
    struct Point { float x,y; };
    const std::vector<std::uint16_t> faces{0,1,5,1,2,5,2,3,5,3,4,5};
    for (const float sign : {-1.f,1.f}) {
        // The upper arm edge crosses the joint, turns down the medial
        // wall, then returns below the shoulder. The last point is unused.
        const std::vector<Point> arm{{3*sign,0},{1*sign,0},{0,.25f},
            {-.25f,1.5f},{0,3},{3*sign,3},{1.5f*sign,0}};
        const auto select=[&](float stop,bool linked) {
            return outerShoulderRim<Point>(arm,faces,{2.*sign,2.,sign,0.},
                [&](Point p) { return linked && sign*p.x>2.f; },
                [&](Point p) { return sign*p.x>=stop; });
        };
        if (select(-1.f,true)!=std::vector<bool>{false,true,true,false,false,false,false}) return false;
        if (select(.5f,true)!=std::vector<bool>{false,true,false,false,false,false,false}) return false;
        if (select(-1.f,false)!=std::vector<bool>(arm.size())) return false;
    }
    return true;
}

static bool checkFittedTrunkContact() {
    // A pinned shoulder, a transition vertex and a free chest vertex.
    // The fitted target replaces only its share of the inherited motion.
    const std::vector<XY> base{{10.,4.},{8.,4.},{6.,4.}};
    const std::vector<XY> offsets{{0.,0.},{-1.,2.},{-2.,4.}};
    const std::vector<double> weights{0.,.5,1.};
    auto points=std::vector<XY>{{10.,4.},{12.,8.},{13.,9.}};
    WeldPose{{},base,offsets,weights}.applyContour(points);
    if (points!=std::vector<XY>{{10.,4.},{9.,8.},{4.,8.}}) return false;
    // A side-only correction must still add to the solved position.
    WeldPose{{},base,offsets}.applyContour(points);
    return points==std::vector<XY>{{10.,4.},{8.,10.},{2.,12.}};
}

static bool checkShoulderSupport() {
    // The two pins bound a welded shoulder. Continue towards the neck, but
    // neither down the trunk nor onto a disconnected island at neck height.
    const std::vector<XY> rest{{0.,0.},{0.,1.},{1.,0.},{1.,1.},{.5,-1.},
        {0.,2.},{1.,2.},{2.,0.},{3.,0.},{2.,1.}};
    const std::vector<Face> faces{{0,1,2},{1,3,2},{0,2,4},{1,5,3},{3,5,6},{7,8,9}};
    std::vector<bool> seam(rest.size());
    seam[0]=seam[1]=true;
    const std::map<std::uint32_t,std::vector<bool>> contacts{{1,seam}};
    const auto fixed=shoulderSupport(rest,faces,contacts,{0.,-1.},{0.,1.},3.);
    if (fixed!=std::vector<bool>{true,true,true,true,true,false,false,false,false,false}) return false;
    auto rotated=rest;
    for (auto& p : rotated) p={4.-p[1],3.+p[0]};
    if (shoulderSupport(rotated,faces,contacts,{5.,3.},{-1.,0.},3.)!=fixed) return false;
    if (shoulderSupport(rest,faces,{},XY{},{0.,1.},3.)!=std::vector<bool>(rest.size())) return false;
    std::vector<std::vector<XY>> keys(4,rest);
    keys[3][2][0]+=.15;
    auto goal=keys;
    for (auto& p : goal[3]) p[0]+=.1;
    const auto before=keys;
    fitFreeFront(rest,faces,fixed,2,2,0,keys,goal);
    for (unsigned i=0;i<rest.size();++i)
        if (keys[3][i]!=(fixed[i] ? before[3][i] : goal[3][i])) return false;
    return true;
}

static bool checkShoulderPriority() {
    // Both end poses have positive area, but a straight move to the fitted
    // target would take the third point through the rotating shoulder edge.
    const std::vector<XY> rest{{0.,0.},{1.,0.},{0.,1.},{5.,0.},{6.,0.},{5.,1.}};
    const std::vector<Face> faces{{0,1,2},{3,5,4}};
    const std::vector<bool> pinned{true,true,false,false,false,false};
    std::vector<std::vector<XY>> keys(4,rest);
    keys[3][1]={.5,1.};
    keys[3][2]={-2.,0.};
    const auto welded=keys;
    auto goal=keys;
    goal[3][0]={5.,5.};
    goal[3][1]={4.,3.};
    goal[3][2]={-2.,-3.};
    goal[3][5]={5.2,2.};
    fitFreeFront(rest,faces,pinned,2,2,0,keys,goal);
    if (keys[0]!=rest || keys[3][5]!=goal[3][5] || keys[3][2][1]>=0.) return false;
    for (unsigned k=0;k<4;++k)
        for (unsigned i=0;i<2;++i) if (keys[k][i]!=welded[k][i]) return false;
    for (unsigned j=0;j<=128;++j) {
        const auto t=double(j)/128.;
        const auto x=std::lerp(rest[2][0],keys[3][2][0],t);
        const auto y=std::lerp(rest[2][1],keys[3][2][1],t);
        if ((1.-.5*t)*y-t*x<=0.) return false;
    }
    return true;
}

static bool checkFrontSectionSolve() {
    // The last strip is not connected to the front. It must not inflate
    // the target even when it turns toward the viewer.
    using nijigenerate::autorig::fit3d::XYZ;
    const std::vector<XYZ> rest{{0.,0.,1.},{0.,95.,1.},{10.,0.,1.},{10.,95.,1.},
        {10.,0.,-1.},{10.,95.,-1.},{10.,0.,-2.},{10.,95.,-2.},{9.,0.,-3.}};
    const FrontSections section(rest,{{0,1,2},{1,3,2},{2,3,4},{3,5,4},{6,7,8}});
    const std::vector<XY> posed{{0.,0.},{0.,95.},{10.,0.},{10.,95.},
        {12.,0.},{12.,95.},{12.,0.},{12.,95.},{40.,0.}};
    const auto flat=section.profile(),turned=section.profile(posed);
    if (flat.bounds[0].high!=10. || turned.bounds[0].high!=12.) return false;
    std::vector<XY> drawing;
    for (int y=0;y<96;++y) {
        drawing.push_back({0.,double(y)});
        drawing.push_back({10.,double(y)});
    }
    const std::vector<XY> original{{10.,20.},{10.,50.},{0.,50.}};
    const std::vector<Face> faces{{0,1,2}};
    const std::vector<bool> locked{true,false,false};
    auto mesh=original;
    fitOutlineRows(flat,flat,drawing,drawing,faces,locked,mesh);
    if (mesh!=original) return false;
    fitOutlineRows(flat,turned,drawing,drawing,faces,locked,mesh);
    if (mesh[0]!=original[0] || mesh[1]!=XY{12.,50.} || mesh[2]!=original[2]) return false;
    // A shoulder held by the grid must retain the same share of support
    // through the outline solve. Welded vertices always remain fixed.
    for (const double free : {0.,.5,1.}) {
        auto supported=original;
        const std::array<double,3> freedom{1.,free,1.};
        fitOutlineRows(flat,turned,drawing,drawing,faces,locked,supported,{},freedom);
        if (supported[0]!=original[0] || supported[1]!=XY{10.+2.*free,50.} ||
                supported[2]!=original[2]) return false;
    }
    // The first solve may have lost part of its travel to edge limits.
    // Continue from the measured ink, without adding the full travel twice.
    auto partial=drawing;
    for (auto& p : partial) if (p[0]>0.) p[0]=11.;
    mesh[1][0]=11.;
    fitOutlineRows(flat,turned,drawing,partial,faces,locked,mesh,original);
    if (mesh[0]!=original[0] || mesh[1]!=XY{12.,50.} || mesh[2]!=original[2]) return false;
    auto front=original;
    front[1][0]=11.;
    mesh[1][0]=11.;
    fitOutlineRows(flat,turned,drawing,partial,faces,locked,mesh,front);
    if (mesh!=front) return false;
    // Reflect about a line away from the rig origin. The same exposed strip
    // now opens on the left and the face order reverses.
    auto left=posed;
    for (auto& p : left) p[0]=10.-p[0];
    auto leftRest=rest;
    for (auto& p : leftRest) p[0]=10.-p[0];
    const FrontSections reflected(leftRest,{{0,2,1},{1,2,3},{2,4,3},{3,4,5},{6,8,7}});
    for (auto& p : partial) p[0]=10.-p[0];
    for (auto& p : mesh) p[0]=10.-p[0];
    auto reflectedFront=original;
    for (auto& p : reflectedFront) p[0]=10.-p[0];
    fitOutlineRows(flat,reflected.profile(left),drawing,partial,faces,locked,mesh,reflectedFront);
    if (mesh[0]!=reflectedFront[0] || mesh[1]!=XY{-2.,50.} || mesh[2]!=reflectedFront[2]) return false;
    mesh=original;
    // The solver must also retract a rim already carried too far by the grid.
    auto over=drawing;
    for (auto& p : over) if (p[0]>0.) p[0]=13.;
    mesh[1][0]=13.;
    fitOutlineRows(flat,turned,drawing,over,faces,locked,mesh);
    return mesh[0]==original[0] && mesh[1]==XY{12.,50.};
}

static bool checkWeldedFrontCompression() {
    // A narrow triangle below the shoulder still has positive area.
    // Its free corner must be able to move across the blocked direction.
    const std::vector<Face> faces{{0,1,2},{2,1,3},{2,3,4},{4,3,5}};
    const std::vector<bool> held{true,true,false,false,true,true};
    if (weldedFace(faces[0],held) || weldedFace(faces[1],held) ||
        !weldedFace({0,1,5},held)) return false;
    std::vector<XY> reference;
    for (double sign : {1.,-1.}) {
        const std::vector<XY> rest{{0.,0.},{sign,0.},{0.,1.},{sign,1.},{0.,2.},{sign,2.}};
        auto pose=rest;
        pose[2][1]=.03;
        pose[3][1]=.04;
        auto goal=pose;
        goal[2][1]=-.45;
        goal[3][1]=-.35;
        goal[1][0]+=sign;
        relaxWeldFront(rest,faces,held,goal,pose);
        for (unsigned i=0;i<rest.size();++i) {
            if (held[i] && pose[i]!=rest[i]) return false;
            if (!reference.empty() && (std::abs(pose[i][0]+reference[i][0])>1.e-8 ||
                std::abs(pose[i][1]-reference[i][1])>1.e-8)) return false;
        }
        for (const auto& f : faces) {
            const auto a=pose[f[0]],b=pose[f[1]],c=pose[f[2]];
            if (!(sign*((b[0]-a[0])*(c[1]-a[1])-(c[0]-a[0])*(b[1]-a[1]))>.1)) return false;
        }
        reference=pose;
        const auto before=pose;
        relaxWeldFront(rest,faces,held,before,pose);
        if (pose!=before) return false;
    }
    return true;
}

static bool checkStoredRimPrecision() {
    // A long, nearly horizontal edge can pass a relative area test in
    // double precision and collapse when the residual is stored in floats.
    const std::vector<XY> rest{{0.,256.},{1.,256.},{.9,256.0002}};
    const std::vector<Face> faces{{0,1,2}};
    const std::vector<bool> held{true,true,false};
    std::vector<std::vector<XY>> keys(4,rest);
    keys[3]={{0.,256.},{10.,256.},{9.,256.000001}};
    const auto before=keys;
    if (float(keys[3][2][1])!=float(keys[3][0][1])) return false;
    protectInterpolation(rest,faces,held,2,2,0,keys,
        [&](unsigned k,std::size_t i) { return before[k][i]; },true);
    for (unsigned k=0;k<keys.size();++k) {
        if (keys[k][0]!=before[k][0] || keys[k][1]!=before[k][1]) return false;
        if (float(keys[k][2][1])<=float(keys[k][0][1])) return false;
    }
    return keys[0]==rest;
}

int main() {
    if (!checkStoredRimPrecision()) return 25;
    if (!checkWeldedFrontCompression()) return 24;
    if (!checkShoulderSupport()) return 23;
    if (!checkFrontSectionSolve()) return 22;
    if (!checkShoulderPriority()) return 21;
    if (!checkFittedTrunkContact()) return 20;
    if (!checkOuterWeldRim()) return 19;
    if (!checkIndependentWeldRanges()) return 18;
    if (!checkWeldedInterpolation()) return 17;
    if (!checkWeldTransition()) return 16;
    if (!checkLayerClearance()) return 15;
    if (!checkOutlineCurves()) return 12;
    if (!checkSideProjection()) return 13;
    if (!checkSideSupport()) return 14;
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
    // Sub-row motion must not step from one nearest station to the next.
    auto ramp=sheet;
    ramp.rows[0][20]={4.,94.};
    ramp.rows[0][21]={8.,90.};
    const auto between=ramp.slice(20.25);
    if (between.low!=5. || between.high!=93.) return 15;
    ramp.rows[0][21]={};
    if (ramp.slice(20.75).valid()) return 16;
    // A sawtooth residual along one edge of a panel should be damped
    // without smoothing the artwork itself or changing a welded endpoint.
    std::vector<XY> strip;
    std::vector<Face> stripFaces;
    for (std::size_t i=0;i<96;++i) {
        strip.push_back({i%2 ? .2 : -.2,double(i)});
        strip.push_back({1.,double(i)});
        const auto k=i*2;
        if (i) stripFaces.insert(stripFaces.end(),{{k-2,k-1,k},{k-1,k+1,k}});
    }
    auto wavy=strip;
    std::vector<bool> weld(strip.size());
    weld[0]=true;
    for (std::size_t i=1;i<strip.size();++i) wavy[i][0]+=i/2%2 ? .25 : -.25;
    smoothFit(strip,stripFaces,weld,wavy);
    if (wavy.front()!=strip.front()) return 17;
    for (std::size_t i=20;i<160;++i)
        if (std::abs(wavy[i][0]-strip[i][0])>.1 || wavy[i][1]!=strip[i][1]) return 18;
    auto translated=strip;
    for (auto& p : translated) p[0]+=4.;
    wavy=translated;
    smoothFit(strip,stripFaces,std::vector<bool>(strip.size()),wavy);
    for (std::size_t i=0;i<strip.size();++i)
        if (std::abs(wavy[i][0]-translated[i][0])>1.e-10) return 19;
    if (!sheet.matchesRim(sheet) || sheet.matchesRim(Profile{})) return 10;
    // Left and right panel ownership can swap below a crossover. Never
    // continue either side onto the apron or release a shoulder pin.
    const std::vector<XY> back{{0.,10.},{72.,10.},{18.,80.},{95.,80.},{0.,105.}};
    const std::vector<XY> top{{23.,10.},{95.,10.},{0.,80.},{66.,80.},{95.,105.}};
    const std::vector<XY> trim{{40.,10.},{53.,10.},{40.,80.},{53.,80.}};
    PanelRim rim;
    rim.include(sheet,back);
    rim.include(sheet,top);
    rim.include(sheet,trim);
    std::vector<bool> held(back.size());
    rim.pinInterior(sheet,back,back,held);
    if (held!=std::vector<bool>{false,true,true,false,true}) return 12;
    held.assign(top.size(),false);
    held[1]=true;
    rim.pinInterior(sheet,top,top,held);
    if (held!=std::vector<bool>{true,true,false,true,true}) return 13;
    held.assign(trim.size(),false);
    rim.pinInterior(sheet,trim,trim,held);
    if (held!=std::vector<bool>(trim.size(),true)) return 14;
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
    // A cover extends beyond the host. Its free margin should follow the
    // contact even if the inherited panel has already compressed that edge.
    {
        const std::vector<XY> sheet{{0.,0.},{1.,0.},{0.,1.},{5.,5.},{6.,5.},{5.,6.}};
        const std::vector<Face> panels{{0,1,2},{3,4,5}};
        const std::vector<bool> contacts{true,false,true,false,false,false};
        const WeldTransition patch(sheet,panels,contacts,contacts,10.);
        const auto weights=patch.influence(sheet.size());
        auto free=sheet;
        free[1][0]=.35;
        free[3][1]+=1.;
        auto moved=free;
        moved[0][0]=moved[2][0]=.3;
        if (!patch.follow(sheet,free,weights,moved)) return 23;
        if (moved[1][0]<1.25 || moved[1][0]>1.31 || moved[0][0]!=.3 || moved[2][0]!=.3) return 24;
        for (unsigned i=3;i<6;++i) if (weights[i]!=0. || moved[i]!=free[i]) return 25;
        // Rigid translation must not be added twice at the rim.
        free=sheet;
        for (auto& p : free) p[0]+=2.;
        moved=free;
        moved[0][0]=moved[2][0]=3.;
        if (!patch.follow(sheet,free,weights,moved) || std::abs(moved[1][0]-3.-weights[1])>1.e-5)
            return 26;
    }
    // All three edge lengths pass the displacement test on this sliver.
    // The cross-edge shear still has to be limited without moving the seam.
    const std::vector<XY> sliver{{0.,0.},{20.,0.},{10.,.1}};
    auto sheared=sliver;
    sheared[2][0]+=3.;
    constrain(sliver,faces,{true,true,false},sheared);
    if (sheared[0]!=sliver[0] || sheared[1]!=sliver[1] ||
        std::abs(sheared[2][0]-sliver[2][0])>.050001) return 22;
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
    // A positive double area can collapse when the editor stores float positions.
    const std::vector<XY> thin{{100.,100.},{104.,101.},{108.,102.000004}};
    keys.assign(4,thin);
    for (unsigned i=1;i<4;++i) keys[i][2][1]=102.000001;
    protectInterpolation(thin,faces,pinned,2,2,0,keys,
        [&](unsigned,std::size_t v) { return thin[v]; });
    if (keys[0]!=thin) return 7;
    for (unsigned i=1;i<4;++i) {
        if (keys[i][0]!=thin[0]) return 8;
        const auto dx=[&](unsigned v,unsigned d) { return float(keys[i][v][d])-float(keys[i][0][d]); };
        if (dx(1,0)*dx(2,1)<=dx(1,1)*dx(2,0)) return 9;
    }
    // Both quarter-step samples are positive, but the edges cross between them.
    keys.assign(4,triangle);
    keys[2]=keys[3]={{0.,0.},{-.7,0.},{0.,-.5}};
    protectInterpolation(triangle,faces,pinned,2,2,0,keys,
        [&](unsigned,std::size_t v) { return triangle[v]; });
    if (keys[0]!=triangle) return 10;
    for (unsigned i=0;i<=128;++i) {
        const auto at=[&](unsigned v,unsigned d) { return std::lerp(keys[0][v][d],keys[2][v][d],i/128.); };
        if (at(1,0)*at(2,1)<=at(1,1)*at(2,0)) return 11;
    }
    // A folded turned key must not transfer its correction to a frontal
    // pitch key, even if they are corners of the same parameter cell.
    keys.assign(4,triangle);
    keys[1][1][0]=1.05;
    const auto frontal=keys[1];
    keys[2]=keys[3]={{0.,0.},{-.7,0.},{0.,-.5}};
    protectInterpolation(triangle,faces,pinned,2,2,0,keys,
        [&](unsigned,std::size_t v) { return triangle[v]; },true,true);
    if (keys[0]!=triangle || keys[1]!=frontal) return 20;
    for (unsigned k=2;k<4;++k)
        if (keys[k][1][0]*keys[k][2][1]<=keys[k][1][1]*keys[k][2][0]) return 21;
    std::cout<<"Body outline checks passed\n";
}
