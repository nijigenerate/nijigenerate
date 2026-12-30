#pragma once

#include "welding_outer_rim.hpp"

#include <nijigenerate/core/math/homogeneous.hpp>
#include <nijigenerate/core/math/mesh_apply.hpp>
#include <nijigenerate/core/math/source_matrix_inverse.hpp>
#include <nijigenerate/core/math/welding.hpp>
#include <nodes/drawable.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <vector>

namespace nijigenerate::autorig::deterministic::native_detail::seam_detail {
using core::math::welding::Slice;
using core::math::welding::Vec2;
using core::math::welding::WeldingBounds;
using core::math::welding::WeldingMeshRefinement;
using core::math::welding::WeldingSurfaceRefinement;

struct WeldingOverlap {
    Slice<std::ptrdiff_t> indices;
    std::size_t addedVertices{};
    bool topologyChanged{};
    std::vector<std::size_t> outerRim;
};

inline Vec2 subtract(Vec2 a,Vec2 b) { return {a.x-b.x,a.y-b.y}; }

constexpr float overlapTolerance = .001f;
using Triangle = std::array<std::uint16_t, 3>;

inline float coordinateRoundoff(Vec2 point) {
    const auto extent=std::max({1.f,std::abs(point.x),std::abs(point.y)});
    return std::min(overlapTolerance,8.f*std::numeric_limits<float>::epsilon()*extent);
}

inline double cross(Vec2 a, Vec2 b) {
    return double(a.x) * b.y - double(a.y) * b.x;
}

inline WeldingBounds vertexBounds(std::span<const Vec2> vertices) {
    WeldingBounds box{INFINITY, INFINITY, -INFINITY, -INFINITY};
    for (auto p : vertices) {
        box[0]=std::min(box[0],p.x); box[1]=std::min(box[1],p.y);
        box[2]=std::max(box[2],p.x); box[3]=std::max(box[3],p.y);
    }
    return box;
}

inline std::array<double,3> edgeDistances(Vec2 p, const std::array<Vec2,3>& face) {
    const double winding=cross(subtract(face[1],face[0]),subtract(face[2],face[0]));
    if (std::abs(winding)<1e-12) return {-INFINITY,-INFINITY,-INFINITY};
    std::array<double,3> result;
    for (std::size_t i=0;i<3;++i) {
        const auto edge=subtract(face[(i+1)%3],face[i]);
        result[i]=std::copysign(1.,winding)*cross(edge,subtract(p,face[i]))/std::hypot(edge.x,edge.y);
    }
    return result;
}

class WeldingTriangleIndex {
public:
    WeldingTriangleIndex(std::span<const Vec2> vertices, std::span<const std::uint16_t> indices)
        : vertices(vertices), box(vertexBounds(vertices)) {
        if (indices.size()%3 || std::ranges::any_of(indices,[&](auto i){return i>=vertices.size();}))
            throw std::runtime_error("Invalid Welding mesh triangles");
        if (vertices.empty()) return;
        if (std::ranges::any_of(vertices,[](Vec2 p){return !std::isfinite(p.x)||!std::isfinite(p.y);}))
            throw std::runtime_error("Nonfinite Welding mesh vertex");
        for (std::size_t i=0;i<indices.size();i+=3) {
            const Triangle face{indices[i],indices[i+1],indices[i+2]};
            const auto bounds=vertexBounds(points(face));
            const auto [x0,y0]=cell({bounds[0]-overlapTolerance,bounds[1]-overlapTolerance});
            const auto [x1,y1]=cell({bounds[2]+overlapTolerance,bounds[3]+overlapTolerance});
            for (auto x=x0;x<=x1;++x) for (auto y=y0;y<=y1;++y)
                buckets[y*width+x].push_back(faces.size());
            faces.push_back(face);
        }
    }

    std::vector<std::size_t> at(Vec2 p) const {
        std::vector<std::size_t> result;
        if (faces.empty() || p.x<box[0]-overlapTolerance || p.x>box[2]+overlapTolerance ||
            p.y<box[1]-overlapTolerance || p.y>box[3]+overlapTolerance) return result;
        const auto [x,y]=cell(p);
        for (auto face : buckets[y*width+x])
            if (std::ranges::min(edgeDistances(p,points(faces[face])))>=-coordinateRoundoff(p))
                result.push_back(face);
        return result;
    }

    std::vector<Triangle> faces;
private:
    static constexpr int width=48;
    std::array<int,2> cell(Vec2 p) const {
        const auto axis=[](float x,float low,float high) {
            return static_cast<int>(std::clamp((double(x)-low)/std::max(.001,double(high)-low)*width,0.,width-1.));
        };
        return {axis(p.x,box[0],box[2]),axis(p.y,box[1],box[3])};
    }
    std::array<Vec2,3> points(const Triangle& face) const {
        return {vertices[face[0]],vertices[face[1]],vertices[face[2]]};
    }
    std::span<const Vec2> vertices;
    WeldingBounds box;
    std::array<std::vector<std::size_t>,width*width> buckets;
};

class OverlapVertices {
public:
    explicit OverlapVertices(WeldingMeshRefinement& mesh) : mesh(mesh) {
        for (std::size_t i=0; i<mesh.vertices.size(); ++i) record(i);
    }
    template<class Accept> std::uint16_t get(Vec2 point, Accept accept) {
        const auto [x,y]=cell(point);
        auto nearest=mesh.vertices.size();
        const auto roundoff=coordinateRoundoff(point);
        float nearestDistance=roundoff*roundoff;
        for (int dx=-1; dx<=1; ++dx) for (int dy=-1; dy<=1; ++dy) {
            const auto bucket=buckets.find({x+dx,y+dy});
            if (bucket==buckets.end()) continue;
            for (auto i : bucket->second) {
                if (!accept(i)) continue;
                const auto delta=subtract(mesh.vertices[i],point);
                const auto squared=delta.x*delta.x+delta.y*delta.y;
                if (squared<nearestDistance || (squared==nearestDistance && i<nearest)) {
                    nearestDistance=squared;
                    nearest=i;
                }
            }
        }
        return nearest<mesh.vertices.size() ? static_cast<std::uint16_t>(nearest) : add(point);
    }
private:
    std::uint16_t add(Vec2 point) {
        const auto nearest=mesh.vertices.size();
        if (nearest>std::numeric_limits<std::uint16_t>::max())
            throw std::runtime_error("Welding overlap exceeds the mesh vertex limit");
        mesh.vertices.append(point);
        ++mesh.addedVertices;
        record(nearest);
        return static_cast<std::uint16_t>(nearest);
    }
    std::array<std::int64_t,2> cell(Vec2 p) const {
        return {static_cast<std::int64_t>(std::floor(p.x/overlapTolerance)),
            static_cast<std::int64_t>(std::floor(p.y/overlapTolerance))};
    }
    void record(std::size_t index) {
        buckets[cell(mesh.vertices[index])].push_back(index);
    }
    WeldingMeshRefinement& mesh;
    std::map<std::array<std::int64_t,2>,std::vector<std::size_t>> buckets;
};

inline void improveWeldingTriangles(WeldingMeshRefinement& mesh,std::size_t originalVertexCount) {
    if (mesh.vertices.size()==originalVertexCount) return;
    struct EdgeUse { std::size_t face{},next{}; };
    using Edge=std::array<std::uint16_t,2>;
    const auto quality=[&](std::uint16_t a,std::uint16_t b,std::uint16_t c) {
        const auto u=subtract(mesh.vertices[b],mesh.vertices[a]);
        const auto v=subtract(mesh.vertices[c],mesh.vertices[b]);
        const auto w=subtract(mesh.vertices[a],mesh.vertices[c]);
        const auto square=[](Vec2 p) { return double(p.x)*p.x+double(p.y)*p.y; };
        const auto span=std::max({square(u),square(v),square(w)});
        return span>0. ? cross(u,v)/span : 0.;
    };
    for (unsigned pass=0;pass<8;++pass) {
        std::map<Edge,std::vector<EdgeUse>> edges;
        for (std::size_t i=0;i<mesh.indices.size();i+=3) for (std::size_t j=0;j<3;++j) {
            const auto a=mesh.indices[i+j],b=mesh.indices[i+(j+1)%3];
            edges[{std::min(a,b),std::max(a,b)}].push_back({i,j});
        }
        std::vector<bool> changed(mesh.indices.size()/3);
        std::set<Edge> addedEdges;
        bool improved=false;
        for (const auto& entry : edges) {
            const auto& uses=entry.second;
            if (uses.size()!=2) continue;
            const auto [i,j]=uses[0];
            const auto [k,l]=uses[1];
            if (changed[i/3] || changed[k/3]) continue;
            const auto a=mesh.indices[i+j],b=mesh.indices[i+(j+1)%3];
            const auto c=mesh.indices[i+(j+2)%3],d=mesh.indices[k+(l+2)%3];
            const Edge replacement{std::min(c,d),std::max(c,d)};
            if (std::max({a,b,c,d})<originalVertexCount || c==d ||
                mesh.indices[k+l]!=b || mesh.indices[k+(l+1)%3]!=a ||
                edges.contains(replacement) || addedEdges.contains(replacement)) continue;
            const auto q0=quality(a,b,c),q1=quality(b,a,d);
            const auto sign=std::copysign(1.,q0);
            const auto q2=sign*quality(c,d,b),q3=sign*quality(d,c,a);
            if (sign*q1<=0. || std::min(q2,q3)<=std::min(sign*q0,sign*q1)+1.e-6) continue;
            // The same convex four-vertex region is covered after the flip.
            // Its positions, UVs and Welding correspondence remain identical.
            mesh.indices[i]=c; mesh.indices[i+1]=d; mesh.indices[i+2]=b;
            mesh.indices[k]=d; mesh.indices[k+1]=c; mesh.indices[k+2]=a;
            addedEdges.insert(replacement);
            changed[i/3]=changed[k/3]=true;
            improved=true;
        }
        if (!improved) break;
    }
}


inline WeldingSurfaceRefinement refineOverlap(
    std::span<const Vec2> firstPoints, std::span<const std::uint16_t> firstIndices,
    std::span<const Vec2> secondPoints, std::span<const std::uint16_t> secondIndices,
    std::optional<WeldingBounds> bounds, const std::function<bool(Vec2)>& region = {},
    std::optional<std::array<double,4>> shoulder = {},std::vector<bool>* selectedArmRim=nullptr) {
    const WeldingTriangleIndex first(firstPoints,firstIndices), second(secondPoints,secondIndices);
    const auto inBox=[&](Vec2 p) {
        return !bounds || (p.x>=(*bounds)[0] && p.y>=(*bounds)[1] && p.x<=(*bounds)[2] && p.y<=(*bounds)[3]);
    };
    const auto withinBounds=[&](Vec2 p) { return inBox(p) && (!region || region(p)); };
    std::vector<bool> armRim;
    if (shoulder) armRim=outerShoulderRim(secondPoints,secondIndices,*shoulder,withinBounds,
        [&](Vec2 p) { return inBox(p) && !first.at(p).empty(); });
    if (selectedArmRim) *selectedArmRim=armRim;
    WeldingMeshRefinement samples;
    OverlapVertices representatives(samples);
    const auto gather=[&](auto points, auto indices, const WeldingTriangleIndex& other, bool receiving) {
        std::vector<std::ptrdiff_t> group(points.size(),-1);
        std::vector<bool> used(points.size());
        for (auto i : indices) used[i]=true;
        for (std::size_t i=0;i<points.size();++i) {
            const auto p=points[i];
            const bool onArm=!receiving && !armRim.empty() && armRim[i];
            if (used[i] && (withinBounds(p) || onArm) && !other.at(p).empty()) {
                group[i]=representatives.get(p,[&](std::size_t candidate) {
                    const auto q=samples.vertices[candidate];
                    return !receiving || (p.x==q.x && p.y==q.y);
                });
            }
        }
        return group;
    };
    // Seed from the receiving mesh so a nearby donor sample cannot replace
    // a distinct receiving vertex.
    const auto firstGroups=gather(firstPoints,firstIndices,second,true);
    const auto secondGroups=gather(secondPoints,secondIndices,first,false);
    WeldingSurfaceRefinement result{
        {Slice<Vec2>(firstPoints),{},0},{Slice<Vec2>(secondPoints),{},0},
        {}};
    result.correspondence.resize(firstPoints.size(),-1);
    const auto refine=[&](auto& mesh,const WeldingTriangleIndex& input,auto groups,auto original) {
        const auto originalVertexCount=mesh.vertices.size();
        OverlapVertices vertices(mesh);
        std::vector<std::uint16_t> shared;
        std::vector<bool> claimed(mesh.vertices.size());
        for (std::size_t i=0;i<samples.vertices.size();++i) {
            const auto vertex=vertices.get(samples.vertices[i],[&](std::size_t candidate) {
                return !claimed[candidate] && (groups[candidate]<0 || std::size_t(groups[candidate])==i);
            });
            claimed.resize(mesh.vertices.size());
            claimed[vertex]=true;
            shared.push_back(vertex);
        }
        std::vector<std::vector<std::size_t>> insertions(input.faces.size());
        std::vector<bool> present(shared.size());
        for (const auto group : groups)
            if (group>=0) present[group]=true;
        for (std::size_t i=0;i<shared.size();++i) {
            if (present[i]) continue;
            for (auto face : input.at(samples.vertices[i]))
                insertions[face].push_back(i);
        }
        const auto canDraw=[&](const Triangle& face) {
            const auto a=mesh.vertices[face[0]], b=mesh.vertices[face[1]], c=mesh.vertices[face[2]];
            return std::abs(cross(subtract(b,a),subtract(c,a)))>1e-12;
        };
        std::vector<bool> used(mesh.vertices.size());
        for (std::size_t i=0;i<input.faces.size();++i) {
            auto triangle=input.faces[i];
            const auto originalTriangle=triangle;
            for (auto& j : triangle)
                if (groups[j]>=0) j=shared[groups[j]];
            std::vector<Triangle> faces;
            if (triangle==originalTriangle || canDraw(triangle)) faces.push_back(triangle);
            for (auto sample : insertions[i]) {
                const auto point=shared[sample];
                const auto count=faces.size();
                for (std::size_t j=0;j<count;++j) {
                    const auto face=faces[j];
                    if (std::ranges::find(face,point)!=face.end()) continue;
                    const auto sides=edgeDistances(mesh.vertices[point],
                        {mesh.vertices[face[0]],mesh.vertices[face[1]],mesh.vertices[face[2]]});
                    if (std::ranges::min(sides)<-coordinateRoundoff(mesh.vertices[point])) continue;
                    bool replaced=false;
                    for (std::size_t k=0;k<3;++k) {
                        const Triangle split{face[k],face[(k+1)%3],point};
                        if (sides[k]<=0. || !canDraw(split)) continue;
                        if (!replaced) { faces[j]=split; replaced=true; }
                        else faces.push_back(split);
                    }
                }
            }
            for (const auto& face : faces) for (auto point : face) {
                mesh.indices.append(point);
                used[point]=true;
            }
        }
        improveWeldingTriangles(mesh,originalVertexCount);
        const std::span<const std::uint16_t> generated(mesh.indices.data(),mesh.indices.size());
        mesh.topologyChanged=!std::ranges::equal(generated,original);
        std::vector<std::ptrdiff_t> indices(shared.size(),-1);
        for (std::size_t i=0;i<shared.size();++i)
            if (used[shared[i]]) indices[i]=shared[i];
        return indices;
    };
    if (samples.vertices.empty()) {
        result.first.indices=Slice<std::uint16_t>(firstIndices);
        result.second.indices=Slice<std::uint16_t>(secondIndices);
        return result;
    }
    const auto a=refine(result.first,first,firstGroups,firstIndices);
    const auto b=refine(result.second,second,secondGroups,secondIndices);
    for (const auto group : firstGroups)
        if (group>=0 && (a[group]<0 || b[group]<0))
            throw std::runtime_error("Missing coincident mesh vertex inside the Welding overlap");
    result.correspondence.resize(result.first.vertices.size(),-1);
    for (std::size_t i=0;i<a.size();++i)
        if (a[i]>=0 && b[i]>=0) result.correspondence[a[i]]=b[i];
    return result;
}
inline void applyWeldingSurface(const std::shared_ptr<nicxlive::core::nodes::Drawable>& drawable,
    const core::math::welding::WeldingMeshRefinement& refinement) {
    if (!refinement.addedVertices && !refinement.topologyChanged) return;
    using nicxlive::core::nodes::MeshData;
    using core::math::mesh::MeshVertex;
    // Keep the triangles produced by inserting the missing seam vertices.
    auto& source = drawable->nicxlive::core::nodes::Drawable::getMesh();
    struct ExplicitFaces {
        MeshData* source;
        compat::Slice<MeshVertex*> vertices;
        MeshData data;
        MeshData export_() const { return data; }
        bool isBasedOn(MeshData& mesh) const { return source == &mesh; }
    } prepared{&source, {}, {}};
    std::vector<MeshVertex> samples(refinement.vertices.size());
    prepared.vertices.resize(samples.size());
    prepared.data.origin = source.origin;
    prepared.data.vertices.resize(samples.size());
    prepared.data.uvs.resize(samples.size());
    for (std::size_t i = 0; i < samples.size(); ++i) {
        auto& vertex = samples[i];
        vertex.position = refinement.vertices[i];
        if (i < source.vertices.size()) vertex.originalIndex = i;
        prepared.vertices[i] = &vertex;
        prepared.data.vertices.set(i, vertex.position);
        prepared.data.uvs.set(i, vertex.position);
    }
    prepared.data.indices.resize(refinement.indices.size());
    std::copy(refinement.indices.begin(), refinement.indices.end(), prepared.data.indices.begin());
    core::math::mesh::applyMeshToTarget(drawable, prepared.vertices, &prepared, true);
}
inline WeldingOverlap prepareOverlap(
    const std::shared_ptr<nicxlive::core::nodes::Drawable>& first,
    const std::shared_ptr<nicxlive::core::nodes::Drawable>& second,
    const nicxlive::core::math::Mat4& rootToWorld,
    std::optional<std::array<float, 4>> bounds,
    std::vector<nicxlive::core::math::Vec2>& firstRootVertices,
    std::vector<nicxlive::core::math::Vec2>& secondRootVertices,
    const std::function<bool(Vec2)>& region = {},
    std::optional<std::array<double,4>> shoulder = {}) {
    using nicxlive::core::math::Vec2;
    const auto worldToRoot = core::math::source_matrix::inverse(rootToWorld);
    const auto firstToRoot = worldToRoot * first->transform().matrix();
    const auto secondToRoot = worldToRoot * second->transform().matrix();
    const auto inRoot = [](const auto& drawable, const auto& transform) {
        std::vector<Vec2> points;
        const auto& vertices = drawable->getVertices();
        points.reserve(vertices.size());
        for (std::size_t i = 0; i < vertices.size(); ++i) {
            const auto v = vertices.at(i);
            const auto p = core::math::ngTransformHomogeneousPoint(transform, {v.x, v.y, 0});
            points.push_back({p.x, p.y});
        }
        return points;
    };
    if (firstRootVertices.empty()) firstRootVertices = inRoot(first, firstToRoot);
    if (secondRootVertices.empty()) secondRootVertices = inRoot(second, secondToRoot);
    const auto& ai = first->nicxlive::core::nodes::Drawable::getMesh().indices;
    const auto& bi = second->nicxlive::core::nodes::Drawable::getMesh().indices;
    std::vector<bool> armRim;
    auto shared = refineOverlap(firstRootVertices, {ai.data(), ai.size()},
        secondRootVertices, {bi.data(), bi.size()}, bounds, region, shoulder, &armRim);
    // The trace uses receiving indices. Their peers must be existing arm
    // boundary vertices used by the rendered triangles.
    std::vector<std::size_t> outerRim;
    for (std::size_t i=0;i<shared.correspondence.size();++i) {
        const auto j=shared.correspondence[i];
        if (j>=0 && std::size_t(j)<armRim.size() && armRim[j]) outerRim.push_back(i);
    }
    const auto refine = [](const auto& drawable, const auto& toRoot, auto& rootVertices, auto& refinement) {
        const auto toLocal = core::math::source_matrix::inverse(toRoot);
        const auto& original = drawable->getVertices();
        const auto existing = rootVertices.size();
        // A vertex copied to another seam must retain the common position it
        // was created from. Reprojecting it from local space introduces drift.
        for (std::size_t i = existing; i < refinement.vertices.size(); ++i)
            rootVertices.push_back(refinement.vertices[i]);
        for (std::size_t i = 0; i < refinement.vertices.size(); ++i) {
            const auto v = refinement.vertices[i];
            if (i < existing && v.x == rootVertices[i].x && v.y == rootVertices[i].y) {
                refinement.vertices[i] = original.at(i);
                continue;
            }
            const auto p = core::math::ngTransformHomogeneousPoint(toLocal, {v.x, v.y, 0});
            refinement.vertices[i] = {p.x, p.y};
        }
        applyWeldingSurface(drawable, refinement);
    };
    refine(first, firstToRoot, firstRootVertices, shared.first);
    refine(second, secondToRoot, secondRootVertices, shared.second);
    return {std::move(shared.correspondence), shared.first.addedVertices + shared.second.addedVertices,
        shared.first.topologyChanged || shared.second.topologyChanged,std::move(outerRim)};
}

}
