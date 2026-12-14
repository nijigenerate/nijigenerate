#include "depth.hpp"
#include "artwork.hpp"

#include <boost/json/array.hpp>
#include <numbers>
#include <numeric>
#include <stdexcept>

namespace nijigenerate::autorig::fit3d::detail {
namespace {
constexpr auto contourAlpha=.40+.5/255.;
constexpr std::size_t sectors=128,half=sectors/2,quarter=sectors/4;
using Row=std::array<double,sectors+1>;

double alphaAt(const Mask& mask,XY xy) {
    const auto x=static_cast<int>(std::floor(xy[0]))-mask.box[0];
    const auto y=static_cast<int>(std::floor(xy[1]))-mask.box[1];
    if (x<0 || y<0 || x>=static_cast<int>(mask.image.width) || y>=static_cast<int>(mask.image.height)) return 0.;
    return mask.image.rgba[(y*mask.image.width+x)*4+3]/255.;
}

std::vector<std::size_t> occupied(const Row& row,std::size_t start,std::size_t end) {
    std::vector<std::size_t> result;
    for (auto i=start;i<end;++i) if (row[i]>=contourAlpha) result.push_back(i);
    return result;
}

void sew(Row& row,const Row& x,bool tight,double allowance,std::array<std::size_t,2>& counts) {
    const auto first=occupied(row,1,quarter+1),last=occupied(row,sectors-quarter,sectors);
    if (!first.empty() && !last.empty()) {
        const auto a=first.front(),b=last.back();
        if (a+sectors-b-1<=first.size()+last.size() && (!tight || std::abs(x[a]-x[b])<=allowance)) {
            std::fill(row.begin(),row.begin()+a+1,1.);
            std::fill(row.begin()+b,row.end(),1.);
            ++counts[1];
        }
    }
    const auto front=occupied(row,quarter,half),rear=occupied(row,half+1,half+quarter+1);
    if (!front.empty() && !rear.empty()) {
        const auto a=front.back(),b=rear.front();
        if (b-a-1<=front.size()+rear.size() && (!tight || std::abs(x[a]-x[b])<=allowance)) {
            std::fill(row.begin()+a,row.begin()+b+1,1.);
            ++counts[0];
        }
    }
}

MaskPtr aligned(const Mask& mask,std::array<int,4> box,bool extend) {
    auto result=solidImage(box[2]-box[0],box[3]-box[1],{0,0,0,0});
    for (auto y=std::max(box[1],mask.box[1]);y<std::min(box[3],mask.box[3]);++y) {
        int first=-1,last=-1;
        for (auto x=std::max(box[0],mask.box[0]);x<std::min(box[2],mask.box[2]);++x) {
            const auto source=((y-mask.box[1])*mask.image.width+x-mask.box[0])*4;
            const auto target=((y-box[1])*result.width+x-box[0])*4;
            std::copy_n(mask.image.rgba.begin()+source,4,result.rgba.begin()+target);
            if (mask.image.rgba[source+3]>=contourAlpha*255.) {
                if (first<0) first=x-box[0];
                last=x-box[0];
            }
        }
        if (extend && first>=0) {
            const auto row=result.rgba.begin()+(y-box[1])*result.width*4;
            for (int x=0;x<first;++x) std::copy_n(row+4*first,4,row+4*x);
            for (auto x=std::size_t(last+1);x<result.width;++x) std::copy_n(row+4*last,4,row+4*x);
        }
    }
    return std::make_shared<Mask>(Mask{std::move(result),box,mask.names});
}

void retainSewnPatch(std::vector<XY>& points,std::vector<Triangle>& triangles,Bytes& front) {
    std::vector<std::uint32_t> parent(points.size()),counts(points.size());
    std::iota(parent.begin(),parent.end(),0);
    const auto root=[&](std::uint32_t index) {
        while (parent[index]!=index) {
            parent[index]=parent[parent[index]];
            index=parent[index];
        }
        return index;
    };
    for (const auto& [a,b,c] : triangles) {
        parent[root(b)]=root(a);
        parent[root(c)]=root(a);
    }
    for (std::uint32_t i=0;i<points.size();++i) ++counts[root(i)];
    const auto group=std::max_element(counts.begin(),counts.end())-counts.begin();
    std::vector<XY> retained;
    std::vector<std::uint32_t> indices(points.size());
    for (std::uint32_t i=0;i<points.size();++i) if (root(i)==group) {
        indices[i]=static_cast<std::uint32_t>(retained.size());
        retained.push_back(points[i]);
    }
    std::vector<Triangle> faces;
    Bytes sides;
    for (std::size_t i=0;i<triangles.size();++i) if (root(triangles[i][0])==group) {
        const auto [a,b,c]=triangles[i];
        faces.push_back({indices[a],indices[b],indices[c]});
        sides.push_back(front[i]);
    }
    const auto positive=std::count(sides.begin(),sides.end(),1);
    if (positive>0 && static_cast<std::size_t>(positive)<sides.size()) {
        points=std::move(retained);
        triangles=std::move(faces);
        front=std::move(sides);
    }
}
}

Surface joinedShell(std::string name,MaskPtr mask,const Relief& front,const Relief& rear,std::string zone,bool sewSides) {
    const auto rounds=2.*std::numbers::pi;
    const auto angle=linspace(0.,rounds,sectors+1);
    const auto rows=linspace(mask->box[1]-.5,mask->box[3]+.5,2*GarmentRows);
    const auto outlineChart=outline(*mask);
    const auto rasterRows=linspace(mask->box[1],mask->box[3],GarmentRows);
    const auto gauge=std::min(front.gauge(),rear.gauge());
    const auto& support=front.support();
    std::vector<double> axis,radius,datum,positive,negative,clothEase;
    for (const auto y : rows) {
        const auto [center,bodyRadius,mid]=support.slices.at(y);
        const auto [backZ,frontZ]=support.slices.depthBounds(y);
        const auto l=mask->box[0]+interpolate(y,rasterRows,outlineChart.left)*mask->image.width;
        const auto r=mask->box[0]+interpolate(y,rasterRows,outlineChart.right)*mask->image.width;
        if (sewSides) {
            const auto lower=std::min(l,center-bodyRadius),upper=std::max(r,center+bodyRadius);
            axis.push_back((lower+upper)*.5);
            radius.push_back((upper-lower)*.5+gauge);
        } else {
            axis.push_back(center);
            radius.push_back(std::max({bodyRadius,center-l,r-center})+gauge);
        }
        datum.push_back(mid);
        positive.push_back(std::max(frontZ-mid,gauge));
        negative.push_back(std::max(mid-backZ,gauge));
        clothEase.push_back(std::max(radius.back()-bodyRadius,0.)/std::max(radius.back(),gauge));
    }
    const auto smooth=[&](const std::vector<double>& data) {
        return regularize(data,data,std::vector<double>(data.size(),1.),data.size());
    };
    for (auto* reach : {&positive,&negative})
        for (std::size_t r=0;r<rows.size();++r)
            (*reach)[r]+=gauge+clothEase[r]*(*reach)[r];
    for (auto* values : {&axis,&radius,&datum,&positive,&negative}) *values=smooth(*values);
    const auto tight=front.closeFit() && rear.closeFit();
    std::vector<Row> alpha(rows.size()),x(rows.size());
    std::array<std::size_t,2> stitches{};
    for (std::size_t j=0;j<rows.size();++j) {
        for (std::size_t i=0;i<=sectors;++i) {
            x[j][i]=axis[j]+radius[j]*std::cos(angle[i]);
            if (!j || j+1==rows.size()) continue;
            const XY p{x[j][i],rows[j]};
            const auto f=alphaAt(front.mask(),p),r=alphaAt(rear.mask(),p);
            alpha[j][i]=(i%half==0)?std::max(f,r):i<half?f:r;
        }
        if (sewSides) sew(alpha[j],x[j],tight,2.*gauge,stitches);
    }
    if (sewSides) {
        auto across=alpha;
        for (std::size_t j=0;j<rows.size();++j) for (std::size_t i=0;i<sectors;++i)
            across[j][i]=(alpha[j][(i+sectors-1)%sectors]+2.*alpha[j][i]+alpha[j][(i+1)%sectors])*.25;
        for (std::size_t j=1;j+1<rows.size();++j) {
            for (std::size_t i=0;i<sectors;++i)
                alpha[j][i]=(across[j-1][i]+2.*across[j][i]+across[j+1][i])*.25;
            alpha[j][sectors]=alpha[j][0];
        }
    }
    if (tight) for (const int sign : {1,-1}) {
        auto& reach=sign>0?positive:negative;
        for (std::size_t j=0;j<rows.size();++j) for (std::size_t i=0;i<=sectors;++i) {
            const auto sine=std::sin(angle[i]);
            if (alpha[j][i]<contourAlpha || sign*sine<=std::numeric_limits<double>::epsilon()) continue;
            const auto body=support.bodyDepth({x[j][i],rows[j]},sign);
            const auto needed=(body-sign*datum[j]+2.*gauge)/std::abs(sine);
            if (std::isfinite(needed)) reach[j]=std::max(reach[j],needed);
        }
        const auto softened=smooth(reach);
        for (std::size_t j=0;j<rows.size();++j) reach[j]=std::max(reach[j],softened[j]);
    }
    std::vector<XY> points;
    std::vector<Triangle> triangles;
    Bytes faceFront;
    std::map<XY,std::uint32_t> indices;
    const auto vertex=[&](XY xy) {
        if (std::abs(xy[0]-rounds)<=1.e-8) xy[0]=0.;
        const XY key{std::nearbyint(xy[0]*1.e8),std::nearbyint(xy[1]*1.e6)};
        const auto [it,inserted]=indices.try_emplace(key,static_cast<std::uint32_t>(points.size()));
        if (inserted) points.push_back(xy);
        return it->second;
    };
    for (std::size_t j=0;j+1<rows.size();++j) for (std::size_t i=0;i<sectors;++i) {
        const std::array opacity{alpha[j][i],alpha[j][i+1],alpha[j+1][i+1],alpha[j+1][i]};
        if (*std::max_element(opacity.begin(),opacity.end())<contourAlpha) continue;
        const std::array corners{XY{angle[i],rows[j]},XY{angle[i+1],rows[j]},
            XY{angle[i+1],rows[j+1]},XY{angle[i],rows[j+1]}};
        for (const auto& tri : {Triangle{0,1,2},Triangle{0,2,3}}) {
            std::vector<std::uint32_t> polygon;
            for (std::size_t k=0;k<3;++k) {
                const auto a=tri[k],b=tri[(k+1)%3];
                const auto inside=opacity[a]>=contourAlpha,next=opacity[b]>=contourAlpha;
                if (inside) polygon.push_back(vertex(corners[a]));
                if (inside!=next) {
                    const auto t=(contourAlpha-opacity[a])/(opacity[b]-opacity[a]);
                    polygon.push_back(vertex({mix(corners[a][0],corners[b][0],t),mix(corners[a][1],corners[b][1],t)}));
                }
            }
            for (std::size_t k=1;k+1<polygon.size();++k) {
                const auto a=polygon[0],b=polygon[k],c=polygon[k+1];
                if (a!=b && b!=c && c!=a) { triangles.push_back({a,b,c}); faceFront.push_back(i<half); }
            }
        }
    }
    if (triangles.empty()) throw std::invalid_argument("No meshable elliptical artwork for "+name);
    if (stitches[0] && stitches[1]) retainSewnPatch(points,triangles,faceFront);
    Surface result;
    result.name=std::move(name);
    result.zone=std::move(zone);
    result.mask=std::move(mask);
    const auto count=static_cast<std::uint32_t>(points.size());
    for (const auto inset : {0.,gauge}) for (const auto [u,y] : points) {
        const auto sine=std::sin(u),mid=interpolate(y,rows,datum),cx=interpolate(y,rows,axis);
        const auto w=std::max(gauge*.5,interpolate(y,rows,radius)-inset);
        const auto z=std::max(gauge*.5,interpolate(y,rows,sine>=0.?positive:negative)-inset);
        result.points.push_back({cx+w*std::cos(u),y,mid+z*sine});
    }
    for (const auto [a,b,c] : triangles) result.faces.push_back({c,b,a});
    for (const auto [a,b,c] : triangles) result.faces.push_back({a+count,b+count,c+count});
    result.textured=faceFront;
    result.textured.insert(result.textured.end(),faceFront.begin(),faceFront.end());
    std::map<std::array<std::uint32_t,2>,std::optional<Triangle>> boundary;
    for (std::size_t i=0;i<triangles.size();++i) for (std::size_t k=0;k<3;++k) {
        const auto a=triangles[i][k],b=triangles[i][(k+1)%3];
        auto [it,inserted]=boundary.try_emplace({std::min(a,b),std::max(a,b)},Triangle{a,b,faceFront[i]});
        if (!inserted) it->second.reset();
    }
    for (const auto& [key,edge] : boundary) if (edge) {
        const auto [a,b,side]=*edge;
        result.faces.insert(result.faces.end(),{{a,b,b+count},{a,b+count,a+count}});
        result.textured.insert(result.textured.end(),2,side);
    }
    result.details={{"depth_profile","periodic elliptical sections"},{"attachment","shared elliptical section"}};
    for (const auto& [label,names] : {std::pair{"front_source_layers",&front.mask().names},
        std::pair{"rear_source_layers",&rear.mask().names}}) {
        boost::json::array layers;
        for (const auto& layer : *names) layers.emplace_back(layer);
        result.details[label]=std::move(layers);
    }
    if (sewSides) result.details["sewn_side_rows"]=boost::json::object{{"left",stitches[0]},{"right",stitches[1]}};
    result.frontMask=aligned(front.mask(),result.mask->box,sewSides);
    result.reverseMask=aligned(rear.mask(),result.mask->box,sewSides);
    return result;
}
}
