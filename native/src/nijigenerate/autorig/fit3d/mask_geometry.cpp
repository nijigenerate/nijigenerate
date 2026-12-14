#include "geometry.hpp"

#include <map>
#include <set>
#include <stdexcept>

namespace nijigenerate::autorig::fit3d::detail {
namespace {
using Edge=std::array<std::uint32_t,2>;

std::vector<Edge> boundary(std::span<const Triangle> triangles) {
    std::map<Edge,std::size_t> lookup;
    std::vector<std::optional<Edge>> usage;
    for (const auto& face : triangles) for (std::size_t k=0;k<3;++k) {
        const auto a=face[k],b=face[(k+1)%3];
        auto [entry,inserted]=lookup.try_emplace({std::min(a,b),std::max(a,b)},usage.size());
        if (inserted) usage.push_back(Edge{a,b});
        else usage[entry->second].reset();
    }
    std::vector<Edge> edges;
    for (const auto& edge : usage) if (edge) edges.push_back(*edge);
    return edges;
}

}

Bytes resizeAlpha(const Image& image,std::size_t width,std::size_t height,bool box) {
    constexpr auto unit=std::int64_t{1}<<22;
    const auto coefficients=[box](std::size_t input,std::size_t output) {
        std::vector<std::vector<std::pair<std::size_t,std::int64_t>>> result(output);
        const double scale=double(input)/output, filter=std::max(1.,scale),support=filter*(box?.5:1.);
        for (std::size_t i=0;i<output;++i) {
            const auto center=(i+.5)*scale;
            const auto first=std::max<std::ptrdiff_t>(0,static_cast<std::ptrdiff_t>(center-support+.5));
            const auto end=std::min<std::ptrdiff_t>(input,static_cast<std::ptrdiff_t>(center+support+.5));
            std::vector<double> weights;
            double total=0.;
            for (auto j=first;j<end;++j) {
                const auto distance=(j-center+.5)/filter;
                weights.push_back(box?double(distance>-.5 && distance<=.5):std::max(0.,1.-std::abs(distance)));
                total+=weights.back();
            }
            for (std::size_t j=0;j<weights.size();++j)
                result[i].push_back({first+j,static_cast<std::int64_t>(unit*weights[j]/total+.5)});
        }
        return result;
    };
    const auto x=coefficients(image.width,width), y=coefficients(image.height,height);
    Bytes horizontal(width*image.height), result(width*height);
    for (std::size_t row=0;row<image.height;++row) for (std::size_t column=0;column<width;++column) {
        std::int64_t color=unit/2;
        for (const auto& [index,weight] : x[column]) color+=image.rgba[4*(row*image.width+index)+3]*weight;
        horizontal[row*width+column]=static_cast<std::uint8_t>(std::clamp<std::int64_t>(color/unit,0,255));
    }
    for (std::size_t row=0;row<height;++row) for (std::size_t column=0;column<width;++column) {
        std::int64_t color=unit/2;
        for (const auto& [index,weight] : y[row]) color+=horizontal[index*width+column]*weight;
        result[row*width+column]=static_cast<std::uint8_t>(std::clamp<std::int64_t>(color/unit,0,255));
    }
    return result;
}

ShapeOutline shapeOutline(const Mask& mask,double maximum,double threshold) {
    const auto w=mask.image.width,h=mask.image.height;
    const auto step=std::max(1.,std::max(w,h)/maximum);
    const auto nx=std::max<std::size_t>(2,std::nearbyint(w/step));
    const auto ny=std::max<std::size_t>(2,std::nearbyint(h/step));
    const auto resized=resizeAlpha(mask.image,nx,ny);
    const auto alpha=[&](std::size_t x,std::size_t y) {
        return x==0 || y==0 || x>nx || y>ny ? 0. : resized[(y-1)*nx+x-1]/255.;
    };
    const auto point=[&](std::size_t x,std::size_t y) {
        return XY{mask.box[0]+(x-.5)*w/nx,mask.box[1]+(y-.5)*h/ny};
    };
    ShapeOutline result;
    std::map<std::array<double,2>,std::uint32_t> indices;
    const auto vertex=[&](XY p) {
        const XY key{std::nearbyint(p[0]*100000.)/100000.,std::nearbyint(p[1]*100000.)/100000.};
        auto [entry,inserted]=indices.try_emplace(key,static_cast<std::uint32_t>(result.points.size()));
        if (inserted) result.points.push_back(p);
        return entry->second;
    };
    for (std::size_t j=0;j<=ny;++j) for (std::size_t i=0;i<=nx;++i) {
        const std::array values{alpha(i,j),alpha(i+1,j),alpha(i+1,j+1),alpha(i,j+1)};
        if (*std::max_element(values.begin(),values.end())<threshold) continue;
        const std::array corners{point(i,j),point(i+1,j),point(i+1,j+1),point(i,j+1)};
        for (const Triangle triangle : {Triangle{0,1,2},Triangle{0,2,3}}) {
            std::vector<std::uint32_t> polygon;
            for (std::size_t k=0;k<3;++k) {
                const auto a=triangle[k],b=triangle[(k+1)%3];
                if (values[a]>=threshold) polygon.push_back(vertex(corners[a]));
                if ((values[a]>=threshold)!=(values[b]>=threshold)) {
                    const auto t=(threshold-values[a])/(values[b]-values[a]);
                    polygon.push_back(vertex({mix(corners[a][0],corners[b][0],t),mix(corners[a][1],corners[b][1],t)}));
                }
            }
            for (std::size_t k=1;k+1<polygon.size();++k) {
                const auto a=polygon[0],b=polygon[k],c=polygon[k+1];
                if (a!=b && b!=c && c!=a) result.triangles.push_back({a,b,c});
            }
        }
    }
    if (result.triangles.empty()) throw std::invalid_argument("No meshable outline");
    result.boundary=boundary(result.triangles);
    std::set<std::uint32_t> outline;
    for (const auto edge : result.boundary) outline.insert(edge.begin(),edge.end());
    for (const auto p : result.points) {
        auto nearest=inf;
        for (const auto index : outline) {
            const auto q=result.points[index];
            const auto x=p[0]-q[0],y=p[1]-q[1];
            nearest=std::min(nearest,x*x+y*y);
        }
        result.distance.push_back(std::sqrt(nearest));
    }
    return result;
}

Surface maskVolume(std::string name,MaskPtr mask,std::string zone,const SectionDepth& section,
    double resolution,double threshold) {
    const auto outline=shapeOutline(*mask,resolution,threshold);
    const auto depths=section(outline.points,outline.distance);
    Surface result;
    result.name=std::move(name); result.mask=std::move(mask); result.zone=std::move(zone);
    const auto n=static_cast<std::uint32_t>(outline.points.size());
    for (std::size_t i=0;i<n;++i)
        if (depths[0][i]<=depths[1][i]) throw std::invalid_argument("Nonpositive thickness of "+result.name);
    for (const auto& side : depths) for (std::size_t i=0;i<n;++i)
        result.points.push_back({outline.points[i][0],outline.points[i][1],side[i]});
    for (const auto& [a,b,c] : outline.triangles) result.faces.push_back({c,b,a});
    for (const auto& [a,b,c] : outline.triangles) result.faces.push_back({a+n,b+n,c+n});
    for (const auto& [a,b] : outline.boundary) {
        result.faces.push_back({a,b,b+n});
        result.faces.push_back({a,b+n,a+n});
    }
    result.textured.resize(result.faces.size());
    std::fill_n(result.textured.begin(),outline.triangles.size(),1);
    result.details={{"silhouette_vertices",n},{"depth","section prior"}};
    return result;
}

Surface scalpShell(std::span<const XYZ> points,std::span<const Triangle> triangles,MaskPtr mask,
    double headWidth,double headHeight,double chinY) {
    const auto nape=chinY-.155*headHeight;
    std::set<std::uint32_t> used;
    std::vector<Triangle> selected;
    for (const auto& face : triangles) {
        if ((points[face[0]][1]+points[face[1]][1]+points[face[2]][1])/3.>=nape) continue;
        selected.push_back(face);
        used.insert(face.begin(),face.end());
    }
    const auto n=static_cast<std::uint32_t>(used.size());
    std::vector<std::uint32_t> remap(points.size());
    std::vector<XYZ> surface;
    XYZ origin{};
    for (const auto index : used) {
        remap[index]=static_cast<std::uint32_t>(surface.size());
        surface.push_back(points[index]);
        for (std::size_t axis=0;axis<3;++axis) origin[axis]+=points[index][axis]/n;
    }
    for (auto& face : selected) for (auto& index : face) index=remap[index];
    Surface result;
    result.name="Fitted scalp and nape"; result.mask=std::move(mask); result.zone="head";
    for (const auto thickness : {.092,-.026}) for (const auto p : surface) {
        const XYZ d{p[0]-origin[0],p[1]-origin[1],p[2]-origin[2]};
        const auto scale=thickness*headWidth/std::max(1.,std::hypot(d[0],d[1],d[2]));
        result.points.push_back({p[0]+d[0]*scale,p[1]+d[1]*scale,p[2]+d[2]*scale});
    }
    result.faces=selected;
    for (const auto& [a,b,c] : selected) result.faces.push_back({c+n,b+n,a+n});
    for (const auto& [i,j] : boundary(selected)) {
        result.faces.push_back({j,i,i+n});
        result.faces.push_back({j,i+n,j+n});
    }
    result.textured.resize(result.faces.size());
    result.details={{"depth","closed shell offset from standard head posterior chart"}};
    return result;
}
}
