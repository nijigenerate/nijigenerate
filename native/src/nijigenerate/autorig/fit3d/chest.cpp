#include "chest.hpp"

#include "artwork.hpp"
#include <boost/json/array.hpp>
#include <map>
#include <stdexcept>

namespace nijigenerate::autorig::fit3d::detail {
namespace {
std::vector<double> wall(const AnteriorChart& chart,std::span<const XYZ> points,double fallback) {
    XY mean{};
    for (const auto p : points) {
        mean[0]+=p[0]/points.size();
        mean[1]+=p[1]/points.size();
    }
    std::array<std::array<double,4>,3> matrix{};
    std::size_t count=0;
    for (const auto p : points) {
        const auto depth=chart.sample({p[0],p[1]},-inf);
        if (!std::isfinite(depth)) continue;
        ++count;
        const std::array basis{1.,p[0]-mean[0],p[1]-mean[1],depth};
        for (std::size_t row=0;row<3;++row)
            for (std::size_t col=0;col<4;++col) matrix[row][col]+=basis[row]*basis[col];
    }
    if (count<3) return std::vector<double>(points.size(),fallback);
    const auto average=matrix[0][3]/count;
    for (std::size_t column=0;column<3;++column) {
        auto pivot=column;
        for (auto row=column+1;row<3;++row)
            if (std::abs(matrix[row][column])>std::abs(matrix[pivot][column])) pivot=row;
        std::swap(matrix[column],matrix[pivot]);
        const auto divisor=matrix[column][column];
        if (std::abs(divisor)<1.e-12) return std::vector<double>(points.size(),fallback);
        for (auto& value : matrix[column]) value/=divisor;
        for (std::size_t row=0;row<3;++row) if (row!=column) {
            const auto scale=matrix[row][column];
            for (std::size_t i=0;i<4;++i) matrix[row][i]-=scale*matrix[column][i];
        }
    }
    // A few samples on the steep flank do not define a plane outside the
    // rib cage. Regularize partial supports towards their observed mean.
    const auto slope=std::hypot(matrix[1][3],matrix[2][3]);
    const auto gain=1./std::max(1.,slope);
    std::vector<double> result;
    for (const auto p : points) {
        const auto value=matrix[0][3]+matrix[1][3]*(p[0]-mean[0])+matrix[2][3]*(p[1]-mean[1]);
        result.push_back(gain==1.?value:mix(average,value,gain));
    }
    return result;
}

XY limits(std::span<const XYZ> points,std::size_t axis) {
    const auto [a,b]=std::minmax_element(points.begin(),points.end(),[=](XYZ l,XYZ r){return l[axis]<r[axis];});
    return {(*a)[axis],(*b)[axis]};
}

std::vector<double> depths(std::span<const XYZ> points) {
    std::vector<double> result;
    for (const auto p : points) result.push_back(p[2]);
    return result;
}

double crestCoordinate(std::span<const XYZ> points,std::span<const double> z,std::size_t axis) {
    const auto threshold=quantile({z.begin(),z.end()},.95);
    std::vector<double> peak;
    for (std::size_t i=0;i<points.size();++i) if (z[i]>=threshold) peak.push_back(points[i][axis]);
    return median(std::move(peak));
}

boost::json::array names(const Mask& mask) {
    boost::json::array result;
    for (const auto& name : mask.names) result.emplace_back(name);
    return result;
}

bool separateLobes(const Mask& mask,double middle) {
    if (middle<=mask.box[0] || middle>=mask.box[2]) return false;
    std::array<bool,2> present{};
    for (int y=mask.box[1]; y<mask.box[3]; ++y) {
        if (mask.contains({middle,y+.5})) return false;
        for (int x=mask.box[0]; x<mask.box[2]; ++x) {
            const auto side=x+.5>middle;
            present[side] |= mask.contains({x+.5,y+.5});
        }
    }
    return present[0] && present[1];
}

// Fit a continuous family of horizontal sections. The template has two
// sheets over the same XY lattice, joined at the silhouette. Keep the
// original indices and the order of every row on both sheets.
struct ChestProfile {
    std::vector<std::array<XY,2>> boundary;
    double top=inf,bottom=-inf,area=0.,widest=0.,station=0.;
    double upper=2.,lower=2.;

    XY span(double y) const {
        XY range{inf,-inf};
        for (const auto& [a,b] : boundary) {
            if ((a[1]>y)!=(b[1]>y)) {
                const auto x=mix(a[0],b[0],(y-a[1])/(b[1]-a[1]));
                range[0]=std::min(range[0],x);
                range[1]=std::max(range[1],x);
            }
        }
        return range;
    }

    // The exponent of a superellipse controls the transition from a
    // tapered section through a round one to a broad, full section.
    static double radius(double t,double power) {
        return std::pow(std::max(0.,1.-std::pow(std::abs(t),power)),1./power);
    }

    bool fit(const ShapeOutline& outline) {
        for (const auto e : outline.boundary) {
            boundary.push_back({outline.points[e[0]],outline.points[e[1]]});
            for (const auto i : e) {
                const auto p=outline.points[i];
                top=std::min(top,p[1]);
                bottom=std::max(bottom,p[1]);
            }
        }
        return measure();
    }

    bool measure() {
        if (!(bottom>top)) return false;
        widest=area=station=0.;
        // Sample at the resolution of the observed contour. Use the moment
        // of the broadest rows to avoid following a single raster extremum.
        constexpr std::size_t samples=64;
        std::array<double,samples> widths{};
        for (std::size_t i=0;i<samples;++i) {
            const auto bounds=span(mix(top,bottom,(i+.5)/samples));
            const auto width=bounds[1]-bounds[0];
            if (!(width>0.)) return false;
            widths[i]=width;
            widest=std::max(widest,width);
            area+=width*(bottom-top)/samples;
        }
        double mass=0.;
        for (std::size_t i=0;i<samples;++i) {
            const auto weight=std::pow(widths[i]/widest,16.);
            station+=(i+.5)*weight/samples;
            mass+=weight;
        }
        station/=mass;
        const auto exponent=[&](bool below) {
            double best=inf,result=2.;
            for (int j=0;j<=60;++j) {
                const auto power=1.1+j*.05;
                double loss=0.;
                for (std::size_t i=0;i<samples;++i) {
                    const auto v=(i+.5)/samples-station;
                    if ((v>0.)!=below) continue;
                    const auto diff=radius(v/(below?1.-station:station),power)-widths[i]/widest;
                    loss+=diff*diff;
                }
                if (loss<best) { best=loss; result=power; }
            }
            return result;
        };
        upper=exponent(false);
        lower=exponent(true);
        return true;
    }
};

// Fit the front silhouette in the frame of the whole torso. The shoulder
// midpoint alone can be biased by a raised or foreshortened arm.
struct BodyAxis {
    double x,y,lean,shoulders,waist,breadth;
    double at(double row) const { return x+lean*(row-y); }

    explicit BodyAxis(const Joints& j) {
        const auto pair=[&](const char* l,const char* r) {
            const auto& a=j.at(l);
            const auto& b=j.at(r);
            return XY{(a[0]+b[0])*.5,(a[1]+b[1])*.5};
        };
        const auto joint=[&](const char* key){return XY{j.at(key)[0],j.at(key)[1]};};
        const auto arms=pair("UpperArm.L","UpperArm.R");
        const std::array line{joint("Neck"),arms,joint("Chest"),joint("Spine"),joint("Pelvis"),
            pair("Thigh.L","Thigh.R")};
        shoulders=arms[1];
        waist=line[3][1];
        y=line[2][1];
        breadth=std::abs(j.at("UpperArm.L")[0]-j.at("UpperArm.R")[0]);
        std::vector<double> slopes,centers;
        for (const auto a : line) for (const auto b : line)
            if (b[1]-a[1]>std::max(1.,(waist-shoulders)*.25)) slopes.push_back((b[0]-a[0])/(b[1]-a[1]));
        lean=slopes.empty()?0.:median(std::move(slopes));
        for (const auto p : line) centers.push_back(p[0]+lean*(y-p[1]));
        x=median(std::move(centers));
    }
};

// A missing side tag must not turn an isolated half into the entire torso.
// Require a corresponding filled shape across the anatomical axis.
std::array<MaskPtr,2> correspondingSides(const FittingRoles& art,const BodyAxis& body) {
    const auto& a=art.chest;
    if (!art.chestPrimary || !a || a->box[1]>body.y || a->box[3]<body.y ||
            (a->box[0]<body.x && body.x<a->box[2])) return {};
    const auto first=a->box[0]>=body.x?0:1;
    const auto w=a->box[2]-a->box[0],h=a->box[3]-a->box[1];
    double best=.5;
    std::array<MaskPtr,2> result{};
    for (const auto& source : art.chestContours) {
        const auto& b=source.mask;
        if (first?b->box[0]<body.x:b->box[2]>body.x) continue;
        const auto left=std::min(double(a->box[0]),2.*body.x-b->box[2]);
        const auto right=std::max(double(a->box[2]),2.*body.x-b->box[0]);
        const auto top=std::min(a->box[1],b->box[1]),bottom=std::max(a->box[3],b->box[3]);
        if (right-left>2*w || bottom-top>2*h) continue;
        int both=0,either=0;
        for (int i=0;i<32;++i) for (int k=0;k<32;++k) {
            const auto x=mix(left,right,(i+.5)/32.),y=mix(top,bottom,(k+.5)/32.);
            const auto p=a->contains({x,y}),q=b->contains({2.*body.at(y)-x,y});
            both+=p && q;
            either+=p || q;
        }
        if (both>best*either) {
            best=double(both)/either;
            result[first]=a;
            result[1-first]=b;
        }
    }
    return result;
}

struct ChestBand {
    MaskPtr layer;
    double left{},right{},peak{},score{};
};

// Track the connected front panel through the expected chest level. A
// separated ribbon or the flare below the waist is not a supporting row.
ChestBand findBand(const FittingRoles& art,const BodyAxis& body) {
    ChestBand best;
    if (!(body.breadth>0. && body.waist>body.shoulders)) return best;
    constexpr int n=96;
    const auto levels=linspace(body.shoulders,body.waist,n+1);
    for (const auto& source : art.chestContours) {
        const auto& mask=*source.mask;
        if (mask.box[3]<=body.shoulders || mask.box[1]>=body.waist ||
                mask.box[2]-mask.box[0]<body.breadth*.5) continue;
        std::array<XY,n+1> edges{};
        for (int i=0;i<=n;++i) {
            const auto y=levels[i],x=body.at(y);
            auto span=paintedCenterExtents(mask,{x,y});
            // A neckline or an open front separates the two lobes. Confirm
            // filled regions on both sides rather than spanning stray pixels.
            if (source.localized) {
                const auto a=paintedCenterExtents(mask,{x-body.breadth*.25,y});
                const auto b=paintedCenterExtents(mask,{x+body.breadth*.25,y});
                if (std::min(a[1]-a[0],b[1]-b[0])>body.breadth*.1) span={a[0],b[1]};
            }
            if (std::isfinite(span[0])) edges[i]=span;
        }
        const auto width=[&](int i){return edges[i][1]-edges[i][0];};
        for (int i=2;i<n-2;++i) {
            const auto x=body.at(levels[i]),w=width(i);
            if (w<.5*body.breadth || w>2.*body.breadth) continue;
            const auto [left,right]=edges[i];
            if (std::min(x-left,right-x)<.2*w) continue;
            if (std::min({width(i-2),width(i-1),width(i+1),width(i+2)})<w*.85) continue;
            const auto offset=(levels[i]-body.y)/body.breadth;
            const auto run=std::max(1,int(std::round(.2*w*n/(body.waist-body.shoulders))));
            const auto above=width(std::max(0,i-run)),below=width(std::min(n,i+run));
            // Score a local widening, not the widest part of a long coat.
            const auto bulge=(w-.5*(std::min(above,w)+std::min(below,w)))/w;
            if (!source.localized && (bulge<.025 || above>w*1.05 || below>w*1.05)) continue;
            const auto score=w*std::exp(-2.*offset*offset)*(1.+std::min(.2,bulge))*
                (source.localized?2.:1.);
            if (score>best.score) best={source.mask,left,right,levels[i],score};
        }
    }
    return best;
}

// Trace the lower arc on each side separately. When alpha continues into
// the waist, score image gradients along a family of plausible lower arcs.
double lowerArc(const Mask& mask,double center,double y,double radius,bool& observed) {
    std::vector<double> ends;
    constexpr int columns=31;
    for (int i=0;i<columns;++i) {
        const auto x=center+radius*1.4*(double(i)/(columns-1)-.5);
        if (!mask.contains({x,y})) continue;
        auto row=std::floor(y)+.5;
        while (row<y+radius*1.65 && mask.contains({x,row})) row+=1.;
        if (row<y+radius*1.65) ends.push_back(row-.5);
    }
    observed=ends.size()>columns/2;
    if (observed) return quantile(std::move(ends),.8);
    const auto contrast=[&](double x,double row) {
        const auto col=int(std::floor(x))-mask.box[0],line=int(std::floor(row))-mask.box[1];
        const auto step=std::max(1,int(std::round(radius/48.)));
        if (col<0 || col>=int(mask.image.width) || line<step || line+step>=int(mask.image.height)) return 0.;
        const auto* a=mask.image.rgba.data()+4*((line-step)*mask.image.width+col);
        const auto* b=a+8*step*mask.image.width;
        if (a[3]<96 || b[3]<96) return 0.;
        return std::min(1.,(std::abs(a[0]-b[0])+std::abs(a[1]-b[1])+std::abs(a[2]-b[2]))/192.);
    };
    double best=0.,drop=radius;
    for (int j=-12;j<=12;++j) {
        const auto h=radius*(1.+j/32.);
        double support=0.;
        for (int i=0;i<columns;++i) {
            const auto t=1.6*(double(i)/(columns-1)-.5);
            support+=contrast(center+t*radius,y+h*std::sqrt(1.-t*t));
        }
        const auto score=support/columns-std::pow(j/16.,2.);
        if (score>best) { best=score; drop=h; }
    }
    return y+drop;
}

struct SharedBase {
    ChestProfile shape;
    MaskPtr layer;
    double width{};
    XY center{};
    std::array<bool,2> lowerEdge{};
};

SharedBase inferSharedBase(const FittingRoles& art,const BodyAxis& body) {
    const auto band=findBand(art,body);
    if (!band.layer) return {};
    const auto& mask=*band.layer;
    const auto width=band.right-band.left,center=(band.left+band.right)*.5;
    SharedBase result;
    result.layer=band.layer;
    result.center={center,band.peak};
    result.width=width;
    // Both sides are observations of one profile. Sample in the inclined
    // frame first, then pool the lower arcs and the two outside edges.
    const auto radius=width*.25;
    if (radius<2.) return {};
    const auto c=1./std::hypot(1.,body.lean);
    const auto peak=body.y+(band.peak-body.y)/c;
    double drop=0.;
    for (int s=0;s<2;++s) {
        const auto x=center+(s?-radius:radius),y=band.peak-body.lean*(x-center);
        const auto base=lowerArc(mask,x,y,radius,result.lowerEdge[s]);
        drop+=.5*(base-y)*c;
    }
    drop=std::clamp(drop,radius*.5,radius*1.5);
    const auto rise=std::min(band.peak-std::max(double(mask.box[1]),body.shoulders-radius),radius+drop*.5);
    auto& shape=result.shape;
    shape.top=peak-std::max(rise,radius);
    shape.bottom=peak+drop;
    const auto axis=body.x+radius;
    XY last{};
    constexpr int samples=64;
    for (int i=0;i<=samples;++i) {
        const auto t=double(i)/samples;
        const auto row=mix(shape.top,shape.bottom,t);
        const auto v=(row-peak)/(row<peak?peak-shape.top:drop);
        const auto r=radius*ChestProfile::radius(v,2.);
        double observed=0.;
        for (const auto sign : {-1.,1.}) {
            const auto x=center+sign*radius+body.lean*(row-peak)*c;
            const auto y=band.peak+(row-peak)*c-sign*body.lean*radius;
            const auto span=paintedCenterExtents(mask,{x,y});
            const auto edge=sign<0.?x-span[0]:span[1]-x;
            observed+=.5*(std::isfinite(edge)?std::clamp(edge,.8*r,1.2*r):r);
        }
        const XY section{axis-r,axis+mix(r,observed,r/radius)};
        if (i) {
            const auto prev=mix(shape.top,shape.bottom,double(i-1)/samples);
            for (int k=0;k<2;++k) shape.boundary.push_back({XY{last[k],prev},XY{section[k],row}});
        }
        last=section;
    }
    if (!shape.measure()) return {};
    return result;
}

bool fitPaintedBase(const ChestProfile& shape,const Surface& stock,std::span<const double> originalWall,
        const AnteriorChart& thorax,double fallback,double middle,std::vector<XYZ>& points,
        std::vector<double>& depth,boost::json::object& details) {
    struct Row {
        std::vector<std::size_t> vertices;
        double left=inf,right=-inf;
        XY extent{};
        double t=0.;
    };
    std::map<double,Row> rows;
    std::map<XY,XY> sheets;
    double height=0.,rear=0.;
    for (std::size_t i=0;i<points.size();++i) {
        const auto& p=stock.points[i];
        auto& row=rows[p[1]];
        row.vertices.push_back(i);
        row.left=std::min(row.left,p[0]);
        row.right=std::max(row.right,p[0]);
        auto& ends=sheets.try_emplace(XY{p[0],p[1]},XY{inf,-inf}).first->second;
        ends={std::min(ends[0],p[2]),std::max(ends[1],p[2])};
        height=std::max(height,p[2]-originalWall[i]);
        rear=std::max(rear,originalWall[i]-p[2]);
    }
    if (rows.size()<3 || !(height>0.)) return false;
    const auto first=rows.begin()->first,last=rows.rbegin()->first;
    double previousY=first,previousWidth=0.,area=0.;
    // The stock poles have a finite, very small width. Keep the end rows
    // just inside the mask so all faces at the two caps remain distinct.
    for (auto& [y,row] : rows) {
        const auto w=row.right-row.left;
        if (!(w>0.)) return false;
        area+=(w+previousWidth)*(y-previousY)*.5;
        previousWidth=w;
        previousY=y;
        row.t=std::clamp((y-first)/(last-first),1.e-6,1.-1.e-6);
        const auto targetY=mix(shape.top,shape.bottom,row.t);
        row.extent=shape.span(targetY);
        if (!(row.extent[1]>row.extent[0])) return false;
    }
    if (!(area>0.)) return false;
    const auto scale=std::sqrt(shape.area/area);
    for (const auto& [y,row] : rows) for (const auto i : row.vertices) {
        auto& p=points[i];
        p[0]=mix(row.extent[0],row.extent[1],(p[0]-row.left)/(row.right-row.left));
        p[1]=mix(shape.top,shape.bottom,row.t);
    }
    // Estimate the unsupported width along the broadest part of the base.
    // Distinguish lateral overhang from a uniformly enlarged drawing.
    const auto broadY=mix(shape.top,shape.bottom,shape.station);
    const auto baseSpan=shape.span(broadY);
    const auto direction=(baseSpan[0]+baseSpan[1])*.5>middle?1.:-1.;
    const auto outer=direction>0.?baseSpan[1]:baseSpan[0];
    double supported=middle,limit=outer;
    if (std::isfinite(thorax.sample({middle,broadY},-inf))) {
        while (std::abs(limit-supported)>.25) {
            const auto x=(supported+limit)*.5;
            if (std::isfinite(thorax.sample({x,broadY},-inf))) supported=x;
            else limit=x;
        }
    } else supported=outer;
    const auto overhang=std::min(std::abs(outer-supported),shape.widest*.5);
    const auto across=std::sqrt(shape.upper*shape.lower);
    const auto projection=std::hypot(height*scale*std::sqrt(2./across),overhang);
    // The first moment of the unsupported strip moves the apex outward.
    // Pin both silhouette edges and warp the two sheets together.
    const auto offset=direction*std::pow(overhang/shape.widest,2.);
    for (const auto& [y,row] : rows) for (const auto i : row.vertices) {
        const auto u=2.*(stock.points[i][0]-row.left)/(row.right-row.left)-1.;
        points[i][0]+=offset*(1.-u*u)*(row.extent[1]-row.extent[0])*.5;
    }
    const auto plane=wall(thorax,points,fallback);
    depth.resize(points.size());
    // Keep one attachment axis through the footprint. Near an overhang the
    // apparent midpoint of a row can run off the side of the rib cage.
    // The widest row describes the footprint, not the nipple. Weight its
    // upper/lower length ratio by prominence relative to the base height.
    // A symmetric cup stays centered. Lower fullness moves the pole down,
    // more so for a deep overhang than for a shallow one.
    const auto ratio=shape.station/(1.-shape.station);
    const auto leverage=2.*projection/(shape.bottom-shape.top);
    const auto pole=1./(1.+std::pow(ratio,-1.-leverage));
    const auto apexY=mix(shape.top,shape.bottom,pole);
    const auto span=shape.span(apexY);
    auto axis=(span[0]+span[1])*.5;
    // Select a single supported meridian. A silhouette in an oblique
    // drawing can be entirely outside the ribs on the far side.
    const auto supportedAt=[&](double x) {
        for (const auto& [y,row] : rows) {
            const auto level=points[row.vertices.front()][1];
            if (!std::isfinite(thorax.sample({x,level},-inf))) return false;
        }
        return true;
    };
    const auto partial=!supportedAt(axis);
    if (partial) {
        double low=middle,high=axis;
        for (int j=0;j<10;++j) {
            const auto x=(low+high)*.5;
            if (supportedAt(x)) low=x;
            else high=x;
        }
        axis=mix(middle,low,.75);
    }
    const auto mount=[&](const Row& row) {
        const auto first=row.vertices.front();
        const auto other=*std::max_element(row.vertices.begin(),row.vertices.end(),[&](auto l,auto r) {
            return std::abs(points[l][0]-points[first][0])<std::abs(points[r][0]-points[first][0]);
        });
        const auto slope=(plane[other]-plane[first])/(points[other][0]-points[first][0]);
        const auto origin=plane[first]+slope*(axis-points[first][0]);
        return std::min(0.,thorax.sample({axis,points[first][1]},origin)-origin);
    };
    const auto upperSeat=mount(rows.begin()->second),lowerSeat=mount(rows.rbegin()->second);
    const auto sternum=thorax.sample({middle,apexY},fallback);
    // A lower pole leaves an overhang. The rear surface stays attached
    // around the root, then rounds forward into the underside. The rim
    // follows the arm of the overhang rather than the entire chest wall.
    const auto drop=std::max(0.,(pole-.5)*(shape.bottom-shape.top));
    const auto root=thorax.sample({axis,apexY},sternum);
    const auto hanging=drop/(drop+std::max(1.,sternum-root));
    const auto supportedReturn=1.-ease(3.*overhang/shape.widest);
    // Keep the original attachment and upper half exactly. Reparameterize
    // only the lower return. Both position and tangent agree at mid-height.
    const auto returnStation=[&](double t) {
        return t+.75*supportedReturn*ease(2.*t-1.)*(1.-t);
    };
    const auto fold=thorax.sample({middle,shape.bottom},sternum)+drop;
    double maximum=-inf,closest=inf;
    std::size_t apex=0,landmark=0;
    for (const auto& [y,row] : rows) {
        const auto v=returnStation(row.t)-pole;
        const auto vertical=v/(v<0.?pole:1.-pole);
        // Preserve a round return on the inside even when the upper
        // outside surface is nearly tangent to the clavicular region.
        const auto inside=ChestProfile::radius(vertical,v<0.?shape.upper:shape.lower);
        const auto fullness=std::min(1.,2.*hanging);
        const auto section=v<0.?std::pow(inside,mix(1.,2.*shape.upper,fullness)):inside;
        const auto roll=fullness*row.t*row.t*(3.-2.*row.t)*(1.-supportedReturn*ease(2.*row.t-1.));
        // The hanging part turns away from the ribs. Only its supported
        // fraction retains the template's full depth behind the chest wall.
        const auto inset=rear*scale*(1.-roll);
        const auto seat=mix(upperSeat,lowerSeat,row.t);
        // Continue the curvature of the upper thorax through the root.
        // A tilted plane protrudes at both ends of the clavicular edge.
        const auto level=points[row.vertices.front()][1];
        const auto depthAtMiddle=thorax.sample({middle,level},sternum);
        // Estimate curvature on supported ribs. A sample near the tangency
        // with a flank can disappear from one row to the next. Never extend
        // that tangent into the unsupported portion of the opposite side.
        const auto sideDepth=thorax.sample({axis,level},root);
        const auto curvature=std::max(0.,depthAtMiddle-sideDepth)/std::max(1.,(axis-middle)*(axis-middle));
        const auto join=1.-std::min(1.,row.t/pole);
        for (const auto i : row.vertices) {
            const auto& p=stock.points[i];
            const auto range=sheets.at({p[0],p[1]});
            const auto u=2.*(p[0]-row.left)/(row.right-row.left)-1.;
            const auto lateral=ChestProfile::radius(u,across);
            const auto radial=section*lateral;
            const auto front=range[0]!=range[1] && p[2]==range[1];
            const auto dx=points[i][0]-middle;
            const auto recession=curvature*dx*dx;
            const auto chestWall=depthAtMiddle-(partial?std::min(recession,.5*std::abs(dx)):recession);
            const auto attachment=mix(plane[i]+seat,chestWall,join*join*(3.-2.*join));
            const auto rim=mix(attachment,fold,roll);
            if (front) {
                depth[i]=mix(rim,sternum+projection,radial);
                const auto distance=u*u+vertical*vertical;
                if (distance<closest) { closest=distance; landmark=i; }
            } else {
                depth[i]=range[0]==range[1]?rim:mix(rim,attachment-inset,inside*lateral);
            }
            const auto relief=depth[i]-attachment;
            if (relief>maximum) { maximum=relief; apex=i; }
        }
    }
    const auto location=[&](std::size_t i) {
        return boost::json::array{points[i][0],points[i][1],depth[i]};
    };
    details["chest_base_area_px2"]=shape.area;
    details["chest_projection_px"]=maximum;
    details["chest_relief_peak_px"]=location(apex);
    details["chest_nipple_estimate_px"]=location(landmark);
    double lo=0.,hi=1.;
    for (int i=0;i<32;++i) {
        const auto mid=(lo+hi)*.5;
        if (returnStation(mid)<pole) lo=mid;
        else hi=mid;
    }
    details["chest_nipple_station"]=supportedReturn==0.?pole:(lo+hi)*.5;
    details["chest_overhang_px"]=overhang;
    details["chest_profile_station"]=shape.station;
    details["chest_profile_upper"]=shape.upper;
    details["chest_profile_lower"]=shape.lower;
    return true;
}
}

std::array<Surface,2> fitChest(const Template& model,const M40TemplateFit& fitter,
    const TrunkRegistration& trunk,const Surface& torso,const Surface& guide,
    const FittingRoles& art,const Joints& joints,RestView& view) {
    auto painted=art.chest;
    const auto& anatomy=art.chestAnatomy;
    const auto& skin=art.face;
    const auto middle=joints.at("Chest")[0];
    if (!painted) painted=anatomy?anatomy:guide.mask;
    const auto& body=model.parts.at("Torso");
    const auto stockSurface=fitter.makeSurface("Torso","Torso",body.vertices,guide);
    const AnteriorChart stockWall(body.vertices,stockSurface.faces),mountWall(torso.points,torso.faces);
    const std::array labels{"Breasts.L","Breasts.R"};
    const auto chestY=(model.parts.at(labels[0]).pivot[1]+model.parts.at(labels[1]).pivot[1])*.5;
    const auto localScale=trunk.scalesAt(chestY)[0];
    std::vector<XYZ> envelope;
    for (const auto* label : labels) {
        const auto& vertices=model.parts.at(label).vertices;
        envelope.insert(envelope.end(),vertices.begin(),vertices.end());
    }
    const auto [left,right]=limits(envelope,0);
    const auto [top,bottom]=limits(envelope,1);
    const auto scale=std::min({localScale,(painted->box[2]-painted->box[0])/(right-left),
        (painted->box[3]-painted->box[1])/(bottom-top)});
    const auto centerY=std::min(std::max(alphaCenter(*painted)[1],painted->box[1]+scale*(chestY-top)),
        painted->box[3]-scale*(bottom-chestY));
    const BodyAxis axis(joints);
    const auto authored=art.bust[0] && art.bust[1];
    const auto halves=authored?art.bust:correspondingSides(art,axis);
    const auto paired=halves[0] && halves[1];
    const auto shared=paired?SharedBase{}:inferSharedBase(art,axis);
    view.center={axis.x,axis.y};
    view.roll=-std::atan(axis.lean);
    // Estimate the azimuth from the displacement of the anterior drawing
    // relative to the skeleton. An oblique spine alone is not a yaw cue.
    if (shared.layer || paired) {
        const auto width=paired?halves[0]->box[2]-halves[1]->box[0]:shared.width;
        const auto x=paired?(halves[0]->box[2]+halves[1]->box[0])*.5:shared.center[0];
        const auto y=paired?(alphaCenter(*halves[0])[1]+alphaCenter(*halves[1])[1])*.5:shared.center[1];
        const auto displacement=(x-axis.at(y))/std::max(1.,width);
        if (std::abs(displacement)>.03)
            view.yaw=std::atan(3.*displacement)*ease((std::abs(displacement)-.03)/.05);
    }
    const bool drawsAnatomy=authored || (art.chestPrimary &&
        ((anatomy && anatomy->names==painted->names) || separateLobes(*painted,middle)));
    const auto bodyDepth=median(depths(body.vertices));
    std::vector<XYZ> local;
    boost::json::object common;
    if (shared.layer) {
        // Work in a single upright anatomical frame. The template halves
        // have corresponding vertices and opposite winding. Keep the
        // measured asymmetry in the pose, never in their intrinsic sizes.
        const auto c=std::cos(view.roll),s=std::sin(view.roll);
        auto ribs=torso.points;
        for (auto& p : ribs) {
            const auto dx=p[0]-axis.x,dy=p[1]-axis.y;
            p[0]=axis.x+c*dx+s*dy;
            p[1]=axis.y-s*dx+c*dy;
        }
        const AnteriorChart wallChart(ribs,torso.faces);
        const auto& stock=model.parts.at(labels[0]).vertices;
        const auto wallZ=wall(stockWall,stock,bodyDepth);
        std::vector<double> depth;
        local=stock;
        if (stock.size()!=model.parts.at(labels[1]).vertices.size() ||
                !fitPaintedBase(shared.shape,fitter.makeSurface(labels[0],labels[0],stock,guide),
                    wallZ,wallChart,trunk.warp(model.parts.at(labels[0]).pivot)[2],axis.x,local,depth,common)) {
            local.clear();
        } else {
            for (std::size_t i=0;i<local.size();++i) local[i][2]=depth[i];
            // Match the midpoint of the projected silhouette using one yaw
            // for the whole torso. Elevation differences come from roll.
            if (view.yaw!=0.) {
                const auto target=(shared.center[0]-axis.at(shared.center[1]))*c;
                double lo=-std::atan(1.),hi=std::atan(1.);
                for (int step=0;step<24;++step) {
                    const auto angle=(lo+hi)*.5,cs=std::cos(angle),sn=std::sin(angle);
                    double left=inf,right=-inf;
                    for (const auto p : local) {
                        const auto r=std::abs(p[0]-axis.x)*cs;
                        left=std::min(left,p[2]*sn-r);
                        right=std::max(right,p[2]*sn+r);
                    }
                    if ((left+right)*.5<target) lo=angle;
                    else hi=angle;
                }
                view.yaw=(lo+hi)*.5;
            }
        }
    }
    std::array<Surface,2> output;
    for (std::size_t side=0;side<2;++side) {
        const auto& stock=model.parts.at(labels[side]).vertices;
        std::vector<XYZ> points=stock,warped;
        for (const auto p : stock) warped.push_back(trunk.warp(p));
        const auto fallback=median(depths(warped));
        const auto originalWall=wall(stockWall,stock,bodyDepth);
        const auto reference=paired?halves[side]:painted;
        MaskPtr mask;
        auto depthScale=scale;
        auto fittedY=centerY;
        const auto [first,last]=limits(stock,1);
        boost::json::object details;
        std::vector<double> depth;
        ChestProfile shape;
        bool valid=false;
        if (paired) {
            try {
                valid=shape.fit(shapeOutline(*reference));
            } catch (const std::invalid_argument&) {
                // A translucent base may have no meshable outline.
                valid=false;
            }
        }
        if (!local.empty()) {
            const auto c=std::cos(view.roll),s=std::sin(view.roll);
            const auto cy=std::cos(view.yaw),sy=std::sin(view.yaw);
            // The final depth rotation is performed by placeInRestView,
            // identically for the trunk, attached garments and joints.
            const auto place=[&](XYZ p) {
                const auto h=(side?-1.:1.)*(p[0]-axis.x)*cy+p[2]*sy;
                const auto v=p[1]-axis.y;
                return XYZ{axis.x+c*h-s*v,axis.y+s*h+c*v,p[2]};
            };
            for (std::size_t i=0;i<points.size();++i) points[i]=place(local[i]);
            depth=depths(points);
            details=common;
            for (auto key : {"chest_relief_peak_px","chest_nipple_estimate_px"}) {
                auto& a=details.at(key).as_array();
                auto p=place({a[0].to_number<double>(),a[1].to_number<double>(),a[2].to_number<double>()});
                a={p[0],p[1],p[2]};
            }
            fittedY=shared.center[1];
            details["chest_fit"]="contour";
            details["chest_contour_layers"]=names(*shared.layer);
            details["chest_axis_px"]=boost::json::array{axis.x,axis.y};
            details["chest_axis_dx_dy"]=axis.lean;
            details["chest_lower_edge"]=shared.lowerEdge[side]?"alpha":"estimated";
            if (anatomy) mask=anatomy;
        } else if (valid && fitPaintedBase(shape,fitter.makeSurface(labels[side],labels[side],
                stock,guide),originalWall,mountWall,fallback,middle,points,depth,details)) {
            if (art.highlights[side]) details["chest_highlight_layers"]=names(*art.highlights[side]);
            if (authored) mask=reference;
            fittedY=alphaCenter(*reference)[1];
            details["chest_fit"]=authored?"paired":"matched";
        } else if (paired) {
            const auto [x0,x1]=limits(stock,0);
            const XY scales{(reference->box[2]-reference->box[0])/(x1-x0),
                (reference->box[3]-reference->box[1])/(last-first)};
            for (auto& p : points) {
                p[0]=reference->box[0]+(p[0]-x0)*scales[0];
                p[1]=reference->box[1]+(p[1]-first)*scales[1];
            }
            depthScale=std::min(localScale,std::sqrt(scales[0]*scales[1]));
            fittedY=(reference->box[1]+reference->box[3])*.5;
            if (authored) mask=reference;
        } else {
            for (auto& p : points) {
                p[0]=p[0]*scale+middle;
                p[1]=(p[1]-chestY)*scale+centerY;
            }
            if (anatomy) {
                auto box=anatomy->box;
                if (side==0) box[0]=std::max(box[0],static_cast<int>(std::nearbyint(middle)));
                else box[2]=std::min(box[2],static_cast<int>(std::nearbyint(middle)));
                if (box[2]>box[0]) mask=crop(*anatomy,box);
            }
        }
        if (depth.empty()) {
            details["chest_fit"]="template";
            depth=wall(mountWall,points,fallback);
            for (std::size_t i=0;i<points.size();++i) depth[i]+=(stock[i][2]-originalWall[i])*depthScale;
        }
        for (std::size_t i=0;i<points.size();++i) points[i][2]=depth[i];
        const auto x=limits(points,0),y=limits(points,1),trunkY=limits(warped,1);
        details["chest_layers"]=names(*reference);
        if (drawsAnatomy) details["painted_chest_layers"]=names(*reference);
        details["chest_center_y_px"]=fittedY;
        if (paired || shared.layer) details["chest_crest_x_px"]=crestCoordinate(points,depth,0);
        details["chest_crest_y_px"]=crestCoordinate(points,depth,1);
        details["chest_width_px"]=x[1]-x[0];
        details["chest_height_px"]=y[1]-y[0];
        details["height_with_trunk_warp_px"]=trunkY[1]-trunkY[0];
        auto fittedGuide=guide;
        fittedGuide.mask=mask?mask:skin;
        if (!mask) fittedGuide.solidRgb=dominantColor(skin->image);
        output[side]=fitter.makeSurface(labels[side],labels[side],std::move(points),fittedGuide,details);
    }
    return output;
}
}
