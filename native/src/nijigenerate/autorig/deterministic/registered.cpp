#include "detail/registered.hpp"
#include "detail/head_look_arc.hpp"
#include "detail/head_template_data.hpp"
#include "detail/hair_surface.hpp"
#include "linear.hpp"
#include "workflow_options.hpp"
#include <array>
#include <map>
#include <numbers>
#include <numeric>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace nijigenerate::autorig::deterministic::registered {
using namespace detail;
namespace {
Json duplicateObject(const Json& source) {
    SettingsJsonObject result;
    const auto members = source.sourceObjectRef();
    for (const auto& member : members) result[member.name] = member.item;
    return result;
}

double gridDepth(const Json& surface,Point2 p) {
    const auto m=ngRigNumbers(at(surface,"parent_to_root"));
    const auto x=p[0]-m[2],y=p[1]-m[5],det=m[0]*m[4]-m[1]*m[3];
    return sample(ngRigNumbers(at(surface,"xs")),ngRigNumbers(at(surface,"ys")),
        ngRigNumbers(at(surface,"depth_model_units")),{(m[4]*x-m[1]*y)/det,(m[0]*y-m[3]*x)/det});
}

// Record where the bangs themselves cover the temples in the painted neutral
// pose. Sample from the rim into the fringe so a narrow painted parting
// keeps its width as the scalp rotates underneath it.
Json fringeTempleCoverage(const Json& observation, const Json& skin,
        const std::vector<head_surface::Row>& rim, head_surface::Frame frame,
        double eyeY, double width) {
    constexpr std::size_t taps=4;
    compat::Slice<Point2> probes;
    for (const auto& row : rim) for (int side=0;side<2;++side) {
        for (std::size_t i=0;i<taps;++i) {
            const double fraction=(i+.5)/(2.*taps);
            const auto p=frame.model({std::lerp(row.bounds[side],row.bounds[1-side],fraction),row.y,0.});
            probes.append(Point2{p[0],p[1]});
        }
    }
    std::vector<bool> fringe(probes.size());
    const auto order=ngRigNumbers(at(skin,"draw_order_zsort_path"));
    for (const auto& layer : at(observation,"materials").sourceArrayValue()) {
        const auto role=at(layer,"role").as_string().view();
        if (role!="hair_front" || at(layer,"static").as_bool() ||
                layer.sourceObjectRef().if_contains("receiver")) continue;
        const auto path=ngRigNumbers(at(layer,"draw_order_zsort_path"));
        if (std::lexicographical_compare(order.begin(),order.end(),path.begin(),path.end())) continue;
        compat::Slice<bool> mask;
        observation::ngRigAlphaCoverage(layer,probes,text("alpha_runs_32"),&mask);
        for (std::size_t i=0;i<mask.size();++i) fringe[i]=fringe[i] || mask[i];
    }
    SettingsJsonArray result;
    for (std::size_t i=0;i<rim.size();++i) {
        std::array<double,2> overlap{};
        for (std::size_t side=0;side<2;++side) for (std::size_t j=0;j<taps;++j) {
            const auto k=(i*2+side)*taps+j;
            if (fringe[k]) overlap[side]+=1./taps;
        }
        const double forehead=head_surface::ease((eyeY-rim[i].y)/(.14*width));
        result.append(array({rim[i].y,overlap[0]*forehead,overlap[1]*forehead}));
    }
    return Json(result);
}

// The skeletal shoulder midpoint can lie well below the visible neck, e.g.
// inside a shirt. Locate the painted neckline between the chin and shoulders.
Point2 neckRollBase(const Json& observation, Point2 chin, Point2 shoulders, double radius) {
    const auto axis=sub(shoulders,chin);
    const auto length=norm(axis);
    if (length<=1e-6 || radius<=0.) return shoulders;
    const Point2 side{axis[1]/length,-axis[0]/length};
    constexpr std::size_t rows=32, columns=5;
    compat::Slice<Point2> samples;
    for (std::size_t i=0;i<rows;++i) for (std::size_t j=0;j<columns;++j) {
        const double t=double(i)/(rows-1),dx=(double(j)/(columns-1)-.5)*radius;
        samples.append(Point2{std::lerp(chin[0],shoulders[0],t)+side[0]*dx,
            std::lerp(chin[1],shoulders[1],t)+side[1]*dx});
    }
    std::vector<bool> cloth(samples.size());
    for (const auto& layer : at(observation,"materials").sourceArrayValue()) {
        const auto role=at(layer,"role").as_string().view();
        if (at(layer,"static").as_bool() || role!="bodice" ||
                layer.sourceObjectRef().if_contains("receiver")) continue;
        compat::Slice<bool> hits;
        observation::ngRigAlphaCoverage(layer,samples,text("alpha_runs_32"),&hits);
        for (std::size_t i=0;i<hits.size();++i) cloth[i]=cloth[i] || hits[i];
    }
    // A short band of paint is a neck accessory. A collar covers a sustained
    // run into the shoulders. Where the neck is bare, use its fitted width.
    double span=std::min(length,radius);
    unsigned run=0;
    for (std::size_t i=rows;i-->0;) {
        const auto start=cloth.begin()+i*columns;
        if (std::count(start,start+columns,true)>=3) ++run;
        else if (run>=4) {
            span=std::min(span,length*(i+.5)/(rows-1));
            break;
        } else run=0;
    }
    const double t=span/length;
    return Point2{std::lerp(chin[0],shoulders[0],t),std::lerp(chin[1],shoulders[1],t)};
}

struct EarAttachment {
    Json grid;
    std::vector<Json> layers;
};

// The two outer columns of the facial chart carry the inked side outlines.
// Sample those curves at ear height in the head frame, along with the first
// adjacent strip over the temple to orient the exposed part of the ear.
std::vector<head_surface::Row> headColumn(const head_surface::Fit& skull,
    const head_surface::Frame& frame,std::size_t column) {
    namespace ref=head_surface_reference;
    std::vector<head_surface::Row> rows;
    for (auto r=ref::faceFirst; r<=ref::faceLast; ++r) {
        const auto& vertex=skull.mesh[r*ref::columns+column];
        const auto q=frame.local({vertex[0],vertex[1]});
        rows.push_back({q[1],{q[0],vertex[2]}});
    }
    std::ranges::sort(rows,{},&head_surface::Row::y);
    return rows;
}

void fitSideEars(const Json& program,detail::RegisteredStringAA<Json>& fields,
    const detail::RegisteredUlongAA<Json>& materials,const head_surface::Fit& skull,
    const head_surface::Frame& frame,double eyeY,double foreheadY) {
    const auto left=frame.local({skull.ear[0][0],skull.ear[0][1]});
    const auto right=frame.local({skull.ear[1][0],skull.ear[1][1]});
    const double center=std::midpoint(left[0],right[0]);
    for (const auto& carrier : at(program,"carriers").sourceArrayValue()) {
        const auto& material=aa(materials,ngRigUnsigned(at(carrier,"part")),__LINE__);
        if (at(material,"role").as_string().view()!="ear" ||
            material.sourceObjectRef().if_contains("receiver")) continue;
        const auto contour=observation::ngRigAlphaContour(material);
        const auto rows=head_surface::outlineRows(ngRigPoints(at(contour,"points")),frame,
            ngRigNumber(at(contour,"pixel_step")));
        if (rows.size()<2) continue;
        const double middle=std::midpoint(rows.front().y,rows.back().y);
        const auto span=head_surface::sample(rows,middle);
        const unsigned side=std::midpoint(span[0],span[1])>center;
        const int sign=side ? 1 : -1;
        const auto jaw=frame.local({skull.jaw[side][0],skull.jaw[side][1]});
        // A side-mounted ear occupies the temple band and extends out to the
        // jaw. A crown-mounted ear or a mislabeled piece of central face paint
        // must not acquire this attachment.
        if (rows.front().y<std::midpoint(foreheadY,eyeY) || middle>jaw[1] ||
            sign*span[side]<std::min(sign*(side?right:left)[0],sign*jaw[0])) continue;
        namespace ref=head_surface_reference;
        const auto rim=headColumn(skull,frame,side ? ref::faceColumns-1 : 0);
        const auto temple=headColumn(skull,frame,side ? ref::faceColumns : ref::columns-1);
        auto& grid=aa(fields,at(carrier,"domain_id").as_string().view(),__LINE__);
        compat::Slice<double> depths;
        for (const auto world : ngRigPoints(at(grid,"points"))) {
            const auto q=frame.local(world);
            const auto seam=head_surface::sample(rim,q[1]);
            const auto adjacent=head_surface::sample(temple,q[1]);
            const auto paint=head_surface::sample(rows,q[1]);
            // The portion concealed by facial ink shares the outline depth.
            // Only the free painted width sweeps away from the attachment.
            const double free=std::max(0.,sign*(std::clamp(q[0],paint[0],paint[1])-seam[0]));
            const double dx=std::abs(adjacent[0]-seam[0]),dz=std::min(0.,adjacent[1]-seam[1]);
            const double length=std::hypot(dx,dz);
            const double slope=length>1e-8 ? dz/(length+dx) : 0.;
            depths.append(seam[1]+free*slope);
        }
        set(grid,"depth_model_units",numbersJson(depths));
        set(grid,"temple_ear",true);
    }
}

// Register a crown-spanning accessory along the painted arc where it sits
// on the fringe. Its casing and lens layers keep their relief relative to
// that arc. A separate earring can share this grid below the attachment.
void fitCrownBands(Json& program,detail::RegisteredStringAA<Json>& fields,
        const detail::RegisteredUlongAA<Json>& materials,const hair_surface::Shell& shell,
        double faceWidth) {
    const auto* skull=program.sourceObjectRef().if_contains("rear_hair_surface");
    if (!skull || !(faceWidth>0.)) return;
    const auto center=ngRigNumbers(at(*skull,"center"));
    const double mid=center[0],radius=ngRigNumber(at(at(*skull,"radii"),std::size_t{0}));
    if (!(radius>0.)) return;
    const double eye=ngRigNumber(at(*skull,"eye_y"));
    SettingsJsonArray attachedParts;
    for (const auto& domain : at(program,"domains").sourceArrayValue()) {
        auto& field=aa(fields,at(domain,"id").as_string().view(),__LINE__);
        if (at(field,"reference_component").as_string().view()!="headwear") continue;
        double widest=0.;
        compat::Slice<Point2> band;
        for (const auto& id : at(domain,"parts").sourceArrayValue()) {
            const auto& material=aa(materials,ngRigUnsigned(id),__LINE__);
            if (at(material,"role").as_string().view()!="headwear" ||
                material.sourceObjectRef().if_contains("receiver")) continue;
            compat::Slice<Point2> cloud;
            compat::Slice<double> xs,ys;
            for (auto point : ngRigPoints(at(material,"cloud"))) {
                const auto p=shell.frame.local(point);
                cloud.append(p);xs.append(p[0]);ys.append(p[1]);
            }
            if (cloud.empty()) continue;
            const double left=quantile(xs,.01),right=quantile(xs,.99);
            if (left>mid-.15*faceWidth || right<mid+.15*faceWidth ||
                quantile(ys,.5)>std::midpoint(shell.top,eye) || right-left<=widest) continue;
            band=std::move(cloud);
            widest=right-left;
        }
        if (band.empty()) continue;
        std::map<int,compat::Slice<Point2>> bins;
        for (const auto p : band)
            bins[static_cast<int>(std::floor((p[0]-mid)/(.06*faceWidth)))].append(p);
        std::vector<head_surface::Row> contacts;
        compat::Slice<double> thicknesses;
        for (const auto& [bin,samples] : bins) {
            compat::Slice<double> xs,ys;
            for (const auto p : samples) {xs.append(p[0]);ys.append(p[1]);}
            const double x=quantile(xs,.5),y=quantile(ys,.5);
            const auto world=shell.frame.model({x,y,0.});
            const Point2 p{world[0],world[1]};
            thicknesses.append(quantile(ys,.95)-quantile(ys,.05));
            double support=shell.depth(p,true);
            // A band reaching the temples wraps towards the cranial equator.
            // The fringe field alone is clamped beyond its painted footprint.
            const double u=std::min(1.,std::abs(x-mid)/radius);
            const auto pole=shell.frame.model({mid,y,0.});
            const double front=shell.depth({pole[0],pole[1]},true);
            const double meridian=center[2]+(front-center[2])*std::sqrt(1.-u*u);
            support=std::lerp(support,std::min(support,meridian),head_surface::ease((u-.5)/.35));
            const double shift=support+.012*faceWidth-gridDepth(field,p);
            contacts.push_back({x,{y,shift}});
        }
        if (contacts.size()<2 || quantile(thicknesses,.5)>.4*widest) continue;
        for (const auto& id : at(domain,"parts").sourceArrayValue()) {
            const auto& material=aa(materials,ngRigUnsigned(id),__LINE__);
            const auto cloud=ngRigPoints(at(material,"cloud"));
            std::size_t touching=0;
            for (auto point : cloud) {
                const auto p=shell.frame.local(point);
                if (p[0]<contacts.front().y-.04*faceWidth || p[0]>contacts.back().y+.04*faceWidth) continue;
                if (std::abs(p[1]-head_surface::sample(contacts,p[0])[0])<.15*faceWidth) ++touching;
            }
            if (!cloud.empty() && touching*2>=cloud.size()) attachedParts.append(id);
        }
        auto depths=ngRigNumbers(at(field,"depth_model_units"));
        const auto points=ngRigPoints(at(field,"points"));
        for (std::size_t i=0;i<points.size();++i) {
            const auto p=shell.frame.local(points[i]);
            const auto contact=head_surface::sample(contacts,p[0]);
            const double beyond=std::max({contacts.front().y-p[0],0.,p[0]-contacts.back().y});
            const double distance=std::hypot(beyond,std::max(0.,p[1]-contact[0]));
            depths[i]+=contact[1]*(1.-head_surface::ease((distance-.12*faceWidth)/(.28*faceWidth)));
        }
        set(field,"depth_model_units",numbersJson(depths));
    }
    set(program,"crown_band_parts",Json(attachedParts));
}

// A pendant whose top is painted onto the ear follows that contact in
// depth. Keep the pendant's own relief, shape and independent dynamics.
void attachEarPendants(const Json& program,detail::RegisteredStringAA<Json>& fields,
    const detail::RegisteredUlongAA<Json>& materials,const head_surface::Frame& frame,
    double centerX,double eyeY,const std::vector<EarAttachment>& ears) {
    if (ears.empty()) return;
    for (const auto& domain : at(program,"domains").sourceArrayValue()) {
        auto& surface=aa(fields,at(domain,"id").as_string().view(),__LINE__);
        if (at(surface,"reference_component").as_string().view()!="headwear") continue;
        const auto parts=at(domain,"parts").sourceArrayValue();
        std::vector<Point2> shifts;
        for (const auto& id : parts) {
            const auto& material=aa(materials,ngRigUnsigned(id),__LINE__);
            if (at(material,"role").as_string().view()!="headwear") break;
            const auto cloud=ngRigPoints(at(material,"cloud"));
            if (cloud.empty()) break;
            double top=std::numeric_limits<double>::infinity(),bottom=-top,left=top,right=-top;
            for (const auto p : cloud) {
                const auto q=frame.local(p);
                top=std::min(top,q[1]); bottom=std::max(bottom,q[1]);
                left=std::min(left,q[0]); right=std::max(right,q[0]);
            }
            // Exclude head-spanning pieces and those without a hanging length.
            if ((left<=centerX && right>=centerX) || top>=eyeY || bottom<=eyeY || bottom-top<=right-left) break;
            compat::Slice<Point2> upper;
            for (const auto p : cloud) if (frame.local(p)[1]<=std::lerp(top,bottom,.125)) upper.append(p);
            std::size_t best=0; Point2 contact{0.,0.}; const Json* receiver=nullptr;
            for (const auto& ear : ears) {
                std::vector<bool> seen(upper.size());
                for (const auto& layer : ear.layers) {
                    compat::Slice<bool> hits;
                    if (!observation::ngRigAlphaCoverage(layer,upper,text("alpha_runs_32"),&hits)) continue;
                    for (std::size_t i=0;i<upper.size();++i) seen[i]=seen[i] || hits[i];
                }
                Point2 sum{0.,0.}; std::size_t count=0;
                for (std::size_t i=0;i<upper.size();++i) if (seen[i]) {
                    sum[0]+=upper[i][0]; sum[1]+=upper[i][1]; ++count;
                }
                if (count>best && count*2>=upper.size()) {
                    best=count; contact={sum[0]/count,sum[1]/count}; receiver=&ear.grid;
                }
            }
            if (!receiver) break;
            shifts.push_back({frame.local(contact)[0],gridDepth(*receiver,contact)-gridDepth(surface,contact)});
        }
        if (shifts.empty() || shifts.size()!=parts.size()) continue;
        std::sort(shifts.begin(),shifts.end(),[](Point2 a,Point2 b){ return a[0]<b[0]; });
        auto depths=ngRigNumbers(at(surface,"depth_model_units"));
        const auto points=ngRigPoints(at(surface,"points"));
        for (std::size_t i=0;i<points.size();++i) {
            const auto x=frame.local(points[i])[0];
            const auto hi=std::ranges::upper_bound(shifts,x,{},[](Point2 v){return v[0];});
            if (hi==shifts.begin()) depths[i]+=shifts.front()[1];
            else if (hi==shifts.end()) depths[i]+=shifts.back()[1];
            else { const auto lo=hi-1; depths[i]+=std::lerp((*lo)[1],(*hi)[1],(x-(*lo)[0])/((*hi)[0]-(*lo)[0])); }
        }
        set(surface,"depth_model_units",numbersJson(depths));
    }
}

// Sample the same cranial meridian and material relief that the rear hair
// bake uses. At a silhouette the relief vanishes on the common temple seam.
double scalpDepth(const Json& volume,const Json& capGrid,const head_surface::Frame& frame,Point2 world) {
    const auto c=ngRigNumbers(at(volume,"center")),r=ngRigNumbers(at(volume,"radii"));
    const auto pole=frame.model({c[0],c[1],c[2]});
    const double relief=std::clamp(gridDepth(capGrid,{pole[0],pole[1]})-c[2],-r[2],r[2]);
    std::vector<head_surface::Row> outline,profile;
    const auto rows=[&](const char* name,auto& result) {
        for (const auto& row : at(volume,name).sourceArrayValue()) {
            const auto v=ngRigNumbers(row); result.push_back({v[0],{v[1],v[2]}});
        }
    };
    rows("outline_rows",outline); rows("axial_profile",profile);
    const auto q=frame.local(world);
    const auto edges=head_surface::sample(outline,q[1]);
    const auto u=edges[1]>edges[0] ? (2.*q[0]-edges[0]-edges[1])/(edges[1]-edges[0]) : 1.;
    const auto v=(q[1]-c[1])/r[1];
    const auto section=profile.empty()?Point2{0.,std::max(0.,1.-v*v)}:head_surface::sample(profile,q[1]);
    return c[2]+section[0]+relief*section[1]*std::max(0.,1.-u*u);
}

void fitCrownEars(Json& program,detail::RegisteredStringAA<Json>& fields,
    const detail::RegisteredUlongAA<Json>& materials,const hair_surface::Shell& shell) {
    const auto volume=program.sourceObjectRef().if_contains("rear_hair_surface");
    if (!volume) return;
    const auto& frame=shell.frame;
    const auto center=ngRigNumbers(at(*volume,"center")),radii=ngRigNumbers(at(*volume,"radii"));
    const double eye=ngRigNumber(at(*volume,"eye_y"));
    const double apex=ngRigNumber(at(at(at(*volume,"outline_rows"),std::size_t{0}),std::size_t{0}));
    struct Layer {Json material;Json* grid;};
    std::vector<Layer> hair;
    std::map<std::string,std::vector<Layer>> ears;
    const Json* capGrid=nullptr;
    const auto capId=ngRigUnsigned(at(*volume,"part"));
    for (const auto& carrier : at(program,"carriers").sourceArrayValue()) {
        const auto id=ngRigUnsigned(at(carrier,"part"));
        const auto& material=aa(materials,id,__LINE__);
        auto& grid=aa(fields,at(carrier,"domain_id").as_string().view(),__LINE__);
        if (id==capId) capGrid=&grid;
        const auto role=at(material,"role").as_string();
        if (role.view()=="ear") {
            if (grid.sourceObjectRef().if_contains("temple_ear")) continue;
            const auto bounds=ngRigNumbers(at(material,"bounds"));
            if (frame.local({std::midpoint(bounds[0],bounds[2]),bounds[1]})[1]<std::midpoint(apex,eye))
                ears[std::string(at(carrier,"side").as_string().view())].push_back({material,&grid});
        } else if ((role.view()=="hair_front" || role.view()=="hair_side" || role.view()=="hair_back" || role.view()=="headwear")
            && !material.sourceObjectRef().if_contains("receiver")) hair.push_back({material,&grid});
    }
    if (!capGrid) return;
    std::vector<EarAttachment> attachments;
    SettingsJsonArray frontParts;
    for (auto& [side,layers] : ears) {
        std::stable_sort(layers.begin(),layers.end(),[](const Layer& a,const Layer& b) {
            const auto az=ngRigNumbers(at(a.material,"draw_order_zsort_path")),bz=ngRigNumbers(at(b.material,"draw_order_zsort_path"));
            for (std::size_t i=0;i<std::min(az.size(),bz.size());++i) if (az[i]!=bz[i]) return az[i]>bz[i];
            return ngRigUnsigned(at(a.material,"source_order"))<ngRigUnsigned(at(b.material,"source_order"));
        });
        compat::Slice<Point2> samples;
        for (const auto& layer : layers) {
            const auto cloud=ngRigPoints(at(layer.material,"cloud"));
            const auto stride=std::max<std::size_t>(1,cloud.size()/2000);
            for (std::size_t i=0;i<cloud.size();i+=stride) samples.append(cloud[i]);
        }
        if (samples.empty()) continue;
        std::vector<double> heights;
        for (auto p : samples) heights.push_back(frame.local(p)[1]);
        std::sort(heights.begin(),heights.end());
        Point2 tip{0.,0.};std::size_t tips=0;
        for (auto p : samples) {
            const double y=frame.local(p)[1];
            if (y<=heights.front()+1.) {tip[0]+=p[0];tip[1]+=p[1];++tips;}
        }
        tip={tip[0]/tips,tip[1]/tips};
        // Use the basal paint of each actual layer. A longer lining must
        // never extend a shorter rim to a fictitious frontal attachment.
        const auto basalCloud=[&](const Layer& layer) {
            const auto cloud=ngRigPoints(at(layer.material,"cloud"));
            std::vector<double> ys;
            for (const auto p : cloud) ys.push_back(frame.local(p)[1]);
            auto middle=ys.begin()+ys.size()/2;
            std::nth_element(ys.begin(),middle,ys.end());
            compat::Slice<Point2> roots;
            const auto stride=std::max<std::size_t>(1,cloud.size()/1600);
            for (std::size_t i=0;i<cloud.size();i+=stride)
                if (frame.local(cloud[i])[1]>=*middle) roots.append(cloud[i]);
            return roots;
        };
        const auto rearSamples=basalCloud(layers.front()),frontSamples=basalCloud(layers.back());
        struct Contact {std::size_t hits=0;Point2 ear,hair;const Json* grid=nullptr;
            bool cap=false; double gap=std::numeric_limits<double>::infinity();};
        Contact front{},back{},accessory{};
        for (const auto& patch : hair) {
            const auto role=at(patch.material,"role").as_string();
            const bool isBack=role.view()=="hair_back",isAccessory=role.view()=="headwear";
            if (role.view()=="hair_side" && ngRigNumber(ngRigGet(*patch.grid,literalKey("hair_depth_side_of_face"),Json(0)))<0.) continue;
            const auto& roots=isBack?rearSamples:frontSamples;
            const auto b=ngRigNumbers(at(patch.material,"bounds"));
            compat::Slice<Point2> local;
            for (auto p : roots) if (p[0]>=b[0] && p[0]<=b[2] && p[1]>=b[1] && p[1]<=b[3]) local.append(p);
            auto& hit=isAccessory?accessory:(isBack?back:front);
            const bool cap=ngRigUnsigned(at(patch.material,"uuid"))==capId;
            compat::Slice<bool> mask;
            if (!local.empty() && observation::ngRigAlphaCoverage(patch.material,local,text("alpha_runs_32"),&mask)) {
                std::size_t count=0;Point2 sum{0.,0.};
                for (std::size_t i=0;i<local.size();++i) if (mask[i]) {
                    ++count;sum[0]+=local[i][0];sum[1]+=local[i][1];
                }
                if (count>hit.hits) {
                    Point2 shared{sum[0]/count,sum[1]/count};
                    hit={count,shared,shared,patch.grid,cap,0.};
                }
            } else if (!hit.hits && !isAccessory) {
                // When the painted rim ends behind a lock, sample its nearest
                // actual hair pixel, but retain the existing ear endpoint in XY.
                const auto pixels=ngRigPoints(at(patch.material,"cloud"));
                const auto step=std::max<std::size_t>(1,pixels.size()/640);
                for (const auto point : roots) {
                    const double bound=std::hypot(point[0]-std::clamp(point[0],b[0],b[2]),point[1]-std::clamp(point[1],b[1],b[3]));
                    if (bound>=hit.gap) continue;
                    for (std::size_t j=0;j<pixels.size();j+=step) {
                        const auto q=pixels[j];const double dist=std::hypot(point[0]-q[0],point[1]-q[1]);
                        if (dist<hit.gap) hit={0,point,q,patch.grid,cap,dist};
                    }
                }
            }
        }
        const bool onAccessory=!front.hits && !back.hits && accessory.hits && layers.size()==1;
        if (onAccessory) { front=accessory;back=accessory; }
        if (!front.grid || !back.grid || (!front.hits && !back.hits)) continue;
        const Point2 frontXY=front.ear,backXY=back.ear;
        const double backZ=back.cap ? scalpDepth(*volume,*capGrid,frame,back.hair) : gridDepth(*back.grid,back.hair);
        const double frontZ=gridDepth(*front.grid,front.hair);
        const double tipZ=std::midpoint(frontZ,backZ);
        const Point2 root{std::midpoint(frontXY[0],backXY[0]),std::midpoint(frontXY[1],backXY[1])};
        const auto localRoot=frame.local(root),localTip=frame.local(tip);
        const double sideX=std::clamp((localRoot[0]-center[0])/radii[0],-1.,1.);
        const double slope=-sideX/(1.+std::sqrt(std::max(0.,1.-sideX*sideX)));
        // The two paintings are cut from one ear. Only their common
        // painted width can cover parallax on an exposed section; the full
        // front/back spacing is supported at the basal hair contacts.
        const double span=std::hypot(localTip[0]-localRoot[0],localTip[1]-localRoot[1]);
        const double ux=(localTip[0]-localRoot[0])/span,uy=(localTip[1]-localRoot[1])/span;
        const auto section=[&](Point2 p) { return (p[0]-localRoot[0])*ux+(p[1]-localRoot[1])*uy; };
        const auto transverseAt=[&](Point2 p) { return -(p[0]-localRoot[0])*uy+(p[1]-localRoot[1])*ux; };
        const auto rows=[&](const Json& material) {
            std::map<int,Point2> ranges;
            const double step=std::max(1.,span/32.);
            for (auto world : ngRigPoints(at(material,"cloud"))) {
                const auto p=frame.local(world);
                const int bin=static_cast<int>(std::floor(section(p)/step));
                const double x=transverseAt(p);
                auto [it,fresh]=ranges.try_emplace(bin,Point2{x,x});
                it->second[0]=std::min(it->second[0],x);it->second[1]=std::max(it->second[1],x);
            }
            return ranges;
        };
        const auto rearRows=rows(layers.front().material),frontRows=rows(layers.back().material);
        std::vector<head_surface::Row> overlaps;
        for (const auto& [bin,a] : rearRows) if (const auto it=frontRows.find(bin);it!=frontRows.end()) {
            const auto b=it->second;
            const double overlap=std::max(0.,std::min(a[1],b[1])-std::max(a[0],b[0]));
            overlaps.push_back({(bin+.5)*std::max(1.,span/32.),{overlap,0.}});
        }
        for (std::size_t i=0;i<layers.size();++i) {
            auto& layer=layers[i];
            const double rank=layers.size()>1?double(i)/(layers.size()-1):.5;
            const double rootZ=std::lerp(backZ,frontZ,rank);
            const Point2 anchor{std::lerp(backXY[0],frontXY[0],rank),std::lerp(backXY[1],frontXY[1],rank)};
            const auto q=frame.local(anchor);
            const double dx=localTip[0]-q[0],dy=localTip[1]-q[1],length=std::hypot(dx,dy);
            if (length<=1.) continue;
            const auto axial=[&](Point2 p){return ((p[0]-q[0])*dx+(p[1]-q[1])*dy)/(length*length);};
            const auto points=ngRigPoints(at(*layer.grid,"points"));
            const auto xs=ngRigNumbers(at(*layer.grid,"xs")),ys=ngRigNumbers(at(*layer.grid,"ys"));
            const auto m=ngRigNumbers(at(*layer.grid,"parent_to_root"));
            const auto cellRange=[&](Point2 world) {
                const double det=m[0]*m[4]-m[1]*m[3],x=world[0]-m[2],y=world[1]-m[5];
                const auto cell=[](const auto& axis,double v) {
                    return std::clamp<std::ptrdiff_t>(std::upper_bound(axis.begin(),axis.end(),v)-axis.begin()-1,0,axis.size()-2);
                };
                const auto col=cell(xs,(x*m[4]-y*m[1])/det),row=cell(ys,(y*m[0]-x*m[3])/det);
                double lo=1.,hi=0.;
                for (int j=0;j<2;++j) for (int h=0;h<2;++h) {
                    const double t=axial(frame.local(points[(row+j)*xs.size()+col+h]));
                    lo=std::min(lo,t);hi=std::max(hi,t);
                }
                return std::pair{lo,hi};
            };
            const double baseEnd=std::max(0.,cellRange(anchor).second);
            const auto nearestCell=[](const auto& axis,double value) {
                return std::clamp<std::ptrdiff_t>(std::upper_bound(axis.begin(),axis.end(),value)-axis.begin()-1,0,axis.size()-2);
            };
            const double mx=anchor[0]-m[2],my=anchor[1]-m[5],det=m[0]*m[4]-m[1]*m[3];
            const auto ix=nearestCell(xs,(m[4]*mx-m[1]*my)/det),iy=nearestCell(ys,(m[0]*my-m[3]*mx)/det);
            const double basalWidth=std::hypot(xs[ix+1]-xs[ix],ys[iy+1]-ys[iy]);

            const double tipStart=std::min(1.,cellRange(tip).first);
            compat::Slice<double> depths;
            for (auto world : points) {
                const auto p=frame.local(world);
                const double t=axial(p);
                const double fade=tipStart>baseEnd?head_surface::ease((t-baseEnd)/(tipStart-baseEnd)):std::clamp(t,0.,1.);
                const double transverse=(-(p[0]-q[0])*dy+(p[1]-q[1])*dx)/length;
                const double z=std::lerp(rootZ+slope*transverse,tipZ,fade);
                const double mid=tipZ+slope*transverseAt(p)*(1.-fade);
                const double distance=std::hypot(p[0]-q[0],p[1]-q[1]);
                const double basal=1.-head_surface::ease((distance-basalWidth)/basalWidth);
                const double coverage=overlaps.empty()?0.:head_surface::sample(overlaps,section(p))[0];
                // Leave opaque support on both sides of the seam through yaw
                // and pitch. At the measured base use the real receiver depth.
                const double free=std::clamp(.5*coverage/std::max(1.,std::abs(frontZ-backZ)),0.,1.);
                depths.append(layers.size()==1 ? z : std::lerp(mid,z,std::lerp(free,1.,basal)));
            }
            set(*layer.grid,"depth_model_units",numbersJson(depths));
            set(*layer.grid,"pinna_root",array({root[0],root[1]}));set(*layer.grid,"pinna_tip",array({tip[0],tip[1]}));
            set(*layer.grid,"pinna_accessory_support",onAccessory);
            set(*layer.grid,"pinna_attachment",array({anchor[0],anchor[1],rootZ}));
            set(*layer.grid,"pinna_hair_contacts",array({backZ,frontZ,tipZ,back.hits,front.hits,back.gap,front.gap}));
            // A tuft which ends inside a larger ear is paint on a lining,
            // not another side of the pinna. Match the receiver's sampled
            // field, including its lattice, so welding cannot shear the fur.
            const auto bounds=ngRigNumbers(at(layer.material,"bounds"));
            if (i>0 && i+1<layers.size() && tip[1]<bounds[1]) {
                const auto tuft=ngRigPoints(at(layer.material,"cloud"));
                double best=.5;const Json* receiver=nullptr;
                for (std::size_t j=0;j<i;++j) {
                    const double cover=observation::ngRigAlphaCoverage(layers[j].material,tuft,text("alpha_runs_32"),nullptr);
                    if (cover>best) {best=cover;receiver=layers[j].grid;}
                }
                if (receiver) {
                    for (const auto key:{"bounds","xs","ys","points","parent_to_root","depth_model_units","pinna_attachment"})
                        set(*layer.grid,core::settings::SettingsString(key),at(*receiver,key));
                    set(*layer.grid,"pinna_lining",true);
                }
            }
            attachments.push_back({*layer.grid,{layer.material}});
            if (i+1==layers.size()) frontParts.append(at(layer.material,"uuid"));
        }
    }
    set(program,"pinna_front_parts",Json(frontParts));
    attachEarPendants(program,fields,materials,frame,center[0],eye,attachments);
}

void coupleHeadLookDrivers(SettingsJsonArray& drivers) {
    const auto missing = drivers.size();
    std::array<std::size_t, 3> indices{missing, missing, missing};
    for (std::size_t i = 0; i < drivers.size(); ++i) {
        const auto& driver = drivers[i];
        if (at(driver,"parameter").as_string().view() != "Face::Yaw-Pitch" ||
            at(driver,"bone").as_string().view() != "Head") continue;
        const auto binding = at(driver,"binding").as_string();
        if (binding.view() == "transform.r.x") indices[0] = i;
        else if (binding.view() == "transform.r.y") indices[1] = i;
        else if (binding.view() == "transform.r.z") indices[2] = i;
    }
    enforce(indices[0] != missing && indices[1] != missing,"Missing head angle drivers",265);
    const auto pitchKeys = at(drivers[indices[0]],"values").sourceArrayValue();
    const auto yawKeys = at(drivers[indices[1]],"values").sourceArrayValue();
    enforce(pitchKeys.size() == yawKeys.size(),"Head angle driver keys differ",265);
    double pitchLimit = 0., yawLimit = 0.;
    for (std::size_t i = 0; i < pitchKeys.size(); ++i) {
        enforce(at(pitchKeys[i],"key") == at(yawKeys[i],"key"),"Head angle driver keys differ",265);
        const double pitch = ngRigNumber(at(pitchKeys[i],"value"));
        const double yaw = ngRigNumber(at(yawKeys[i],"value"));
        enforce(std::isfinite(pitch) && std::isfinite(yaw),"Nonfinite head angle driver",265);
        pitchLimit = std::max(pitchLimit,std::abs(pitch));
        yawLimit = std::max(yawLimit,std::abs(yaw));
    }
    enforce(pitchLimit > 0. && pitchLimit < std::numbers::pi/2. &&
        yawLimit > 0. && yawLimit < std::numbers::pi/2.,
        "Head arc limits must be between 0 and 90 degrees",265);
    const head_look::Arc arc(yawLimit,pitchLimit);
    std::array<SettingsJsonArray, 3> values;
    for (std::size_t i = 0; i < pitchKeys.size(); ++i) {
        const auto key = at(pitchKeys[i],"key");
        const double u = ngRigNumber(at(key,std::size_t{0}));
        const double v = ngRigNumber(at(key,std::size_t{1}));
        enforce(std::isfinite(u) && std::isfinite(v) && std::abs(u) <= 1. && std::abs(v) <= 1.,
            "Head arc input must be between -1 and 1",265);
        auto angles = arc.euler(u,v);
        if (u == 0. || v == 0.) {
            // Keep the template's original cardinal samples, including its rounding.
            angles = {ngRigNumber(at(pitchKeys[i],"value")),ngRigNumber(at(yawKeys[i],"value")),0.};
        }
        for (std::size_t axis = 0; axis < angles.size(); ++axis)
            values[axis].append(object({objectField("key",key),objectField("value",angles[axis])}));
    }
    for (std::size_t axis = 0; axis < values.size(); ++axis) {
        if (indices[axis] != missing) set(drivers[indices[axis]],"values",values[axis]);
        else drivers.append(object({objectField("parameter",literalKey("Face::Yaw-Pitch")),
            objectField("bone",literalKey("Head")),objectField("binding",literalKey("transform.r.z")),
            objectField("values",values[axis])}));
    }
    // Only the generated head drivers change. Depth baking records this rotation's
    // projection, which the existing cheek, skin-outline and hair corrections use.
    // Face::Roll is inherited from the neck bone.
}

double neutralChestRelief(compat::Slice<double> xs, compat::Slice<double> ys,
        compat::Slice<double> relief, Point2 p, double reference) {
    // Coordinates are in the registered body frame, in pelvis-to-neck units.
    constexpr double upper = -1.02;
    constexpr double lower = -.44;
    if (p[1] <= upper || p[1] >= lower || std::abs(p[0]) >= .53) return reference;
    const double across = 1. - head_surface::ease((std::abs(p[0]) - .30) / .23);
    const double along = head_surface::ease((p[1] - upper) / .14) *
        head_surface::ease((lower - p[1]) / .12);
    const double baseline = std::lerp(sample(xs, ys, relief, {p[0], upper}),
        sample(xs, ys, relief, {p[0], lower}), (p[1] - upper) / (lower - upper));
    return std::lerp(reference, baseline, across * along);
}

constexpr double defaultChestRelief = .15;

double projectedChestRelief(double width, double height, double offset, double overhang) {
    // All input lengths use the torso length as their unit. A taller outline
    // adds relief independently of its width, offset and overhang.
    const double linearRelief = .28*width + .12*height + .12*offset + .30*overhang;
    // Increase the response for larger outlines while keeping the ordinary
    // scale around the reference relief.
    constexpr double referenceRelief = .18;
    constexpr double extraLargePartGain = .75;
    return linearRelief + extraLargePartGain*std::max(0.,linearRelief-referenceRelief);
}

double chestLobe(Point2 p, Point2 center, Point2 radius, double relief = defaultChestRelief) {
    // Mirror two compact volumes around the sternum. Both fall to zero with
    // zero slope at their edges, so the chest joins the surrounding rib cage.
    const double x = (p[0]-center[0])/radius[0], y = (p[1]-center[1])/radius[1];
    const double support = std::max(0., 1. - x*x - y*y);
    return relief * support * support;
}

struct ChestArc {
    Point2 center;
    double top, bottom;
    std::vector<head_surface::Row> rows;
    bool positiveSide;
    double crestDepth{};
    double relief{};

    double sectionCenter(Point2 span) const {
        return std::clamp(center[0],std::lerp(span[0],span[1],.15),std::lerp(span[0],span[1],.85));
    }

    double blendAt(Point2 p, double medialExtension = 0.) const {
        if (p[1] <= top || p[1] >= bottom) return 0.;
        const auto span = head_surface::sample(rows,p[1]);
        const double x = sectionCenter(span);
        const bool onPositiveSide = p[0]>=x;
        const double side = onPositiveSide ? span[1]-x : x-span[0];
        if (side <= 0.) return 0.;
        // The visible outer rim is a silhouette, not the attachment to the
        // rib cage. Continue the curve behind that rim before handing off to
        // the torso field, with the falloff tied to the local contour width.
        const double radius = onPositiveSide==positiveSide ? 1.5*side : side+medialExtension;
        const double u = (p[0]-x)/radius;
        const double v = (p[1]-center[1])/(p[1]<center[1] ? center[1]-top : bottom-center[1]);
        const double support = std::max(0.,1.-u*u)*std::max(0.,1.-v*v);
        return support * support;
    }
};

struct ChestPair {
    const ChestArc *left{}, *right{};

    explicit operator bool() const { return left && right && left->center[0] < right->center[0]; }

    Point2 weights(Point2 p) const {
        const double y = p[1];
        if (y<=std::max(left->top,right->top) || y>=std::min(left->bottom,right->bottom))
            return {left->blendAt(p),right->blendAt(p)};
        const auto l = head_surface::sample(left->rows,y), r = head_surface::sample(right->rows,y);
        const double leftWidth = l[1]-left->sectionCenter(l);
        const double rightWidth = right->sectionCenter(r)-r[0];
        const double width = std::min(leftWidth,rightWidth);
        if (width<=0.) return {left->blendAt(p),right->blendAt(p)};
        // An observed opening stays open. When the volumes meet, round the
        // inner shoulders into one saddle instead of tapering to two flat rims.
        const double gap = std::max(0.,r[0]-l[1]);
        const double top = std::max(left->top,right->top), bottom = std::min(left->bottom,right->bottom);
        const double envelope = head_surface::ease((y-top)/(.25*(bottom-top))) *
            head_surface::ease((bottom-y)/(.25*(bottom-top)));
        const double extension = (.45*width+.5*gap) * envelope *
            (1.-head_surface::ease(gap/(.65*width)));
        return {left->blendAt(p,extension),right->blendAt(p,extension)};
    }
};

// Fit the free outer/lower rim, avoiding the upper attachment to torso and arm.
// For a joined part, treat the center cut as an attachment, not an outer rim.
std::optional<ChestArc> fitChestArc(const compat::Slice<Point2>& cloud, double splitX,
        bool positive, bool joined) {
    constexpr std::size_t bins = 40;
    const double inf = std::numeric_limits<double>::infinity();
    double left=inf, right=-inf, top=inf, bottom=-inf;
    const auto onSide = [&](Point2 p) { return !joined || ((p[0]>=splitX)==positive); };
    for (const auto p : cloud) {
        if (!onSide(p)) continue;
        left=std::min(left,p[0]); right=std::max(right,p[0]);
        top=std::min(top,p[1]); bottom=std::max(bottom,p[1]);
    }
    if (!(right>left && bottom>top)) return {};
    const auto half = Point2{(right-left)*.5,(bottom-top)*.5};
    const auto mid = Point2{left+half[0],top+half[1]};
    std::array<Point2,bins> edges;
    edges.fill({inf,-inf});
    for (const auto p : cloud) {
        if (!onSide(p)) continue;
        const auto i = std::min(bins-1,static_cast<std::size_t>((p[1]-top)/(bottom-top)*bins));
        edges[i][0]=std::min(edges[i][0],p[0]);
        edges[i][1]=std::max(edges[i][1],p[0]);
    }

    std::vector<head_surface::Row> rows;
    linear::RigMatrix design, target;
    const auto addRimPoint = [&](double x,double y) {
        const double u=(x-mid[0])/half[0], v=(y-mid[1])/half[1];
        design.append(linear::RigRow{u*u,v*v,u,v});
        target.append(linear::RigRow{1.});
    };
    for (std::size_t i=0;i<bins;++i) {
        const double lo=edges[i][0], hi=edges[i][1];
        if (!(hi>lo)) continue;
        const double t=(static_cast<double>(i)+.5)/bins;
        const double y=std::lerp(top,bottom,t);
        rows.push_back({y,{lo,hi}});
        if (t>=.30 && t<=.98) addRimPoint(positive ? hi : lo,y);
        const double inner = positive ? lo : hi;
        if (t>=.80 && t<=.98 && (!joined || std::abs(inner-splitX)>.10*half[0]))
            addRimPoint(inner,y);
    }
    if (rows.size()<bins/2) return {};
    // Some joined illustrations show only the outer flank. In that case the
    // ellipse can be underconstrained, but the broad part of the flank still
    // locates the volume, and every section still uses the observed outline.
    const auto sectionalFit = [&] {
        double widest = 0.;
        for (const auto& row : rows) {
            if (row.y < std::lerp(top,bottom,.30) || row.y > std::lerp(top,bottom,.84)) continue;
            widest=std::max(widest,row.bounds[1]-row.bounds[0]);
        }
        double start=inf,end=-inf;
        for (const auto& row : rows) {
            if (row.y < std::lerp(top,bottom,.30) || row.y > std::lerp(top,bottom,.84) ||
                row.bounds[1]-row.bounds[0]<.95*widest) continue;
            start=std::min(start,row.y); end=std::max(end,row.y);
        }
        const double y=end>=start ? std::midpoint(start,end) : mid[1];
        const auto span=head_surface::sample(rows,y);
        const Point2 center{std::midpoint(span[0],span[1]),y};
        return ChestArc{center,std::lerp(top,y,.20),bottom,rows,positive};
    };
    if (design.size()<10) return sectionalFit();
    linear::RigMatrix fit;
    try {
        fit=linear::ngRigLeastSquares(design,target);
    } catch (const compat::ThrowableException&) {
        return sectionalFit();
    }
    const double a=fit[0][0], b=fit[1][0], c=fit[2][0], d=fit[3][0];
    if (!(a>0. && b>0.)) return sectionalFit();
    const double u=-c/(2.*a), v=-d/(2.*b);
    const double radius=std::sqrt((1.+a*u*u+b*v*v)/b);
    if (!(std::abs(u)<.80 && v>-.60 && v<.86 && radius>.20 && radius<1.6)) return sectionalFit();
    const Point2 center{mid[0]+u*half[0],mid[1]+v*half[1]};
    const auto centerSpan = head_surface::sample(rows,center[1]);
    if (!(center[0]>centerSpan[0] && center[0]<centerSpan[1])) return sectionalFit();
    const double join = std::max(top,center[1]-radius*half[1]);
    return ChestArc{center,join,bottom,std::move(rows),positive};
}

struct ChestProfile {
    Point2 left{-.21,-.72}, right{.21,-.72}, radius{.24,.21};
    bool hasLeft = true, hasRight = true;
    std::optional<ChestArc> leftArc, rightArc;
    double fallbackRelief = defaultChestRelief;

    double fallbackReliefAt(Point2 p) const {
        return (hasLeft && !leftArc ? chestLobe(p,left,radius,fallbackRelief) : 0.) +
            (hasRight && !rightArc ? chestLobe(p,right,radius,fallbackRelief) : 0.);
    }
};
struct NeckSurface {
    Point2 top;
    Point2 down;
    double height;
    double radius;
    double topDepth;
    double baseDepth;
    std::vector<head_surface::Row> outline;

    double station(Point2 p) const { return dot(sub(p,top),down); }
    Point2 across() const { return {down[1],-down[0]}; }
    double distanceToNeck(Point2 p) const {
        const double y=std::max(dot(p,down),outline.front().y);
        const double x=dot(p,across());
        const auto bounds=head_surface::sample(outline,y);
        if (y<=outline.back().y && x>=bounds[0] && x<=bounds[1]) return 0.;
        const auto distanceSquared=[&](Point2 a,Point2 b) {
            const auto edge=sub(b,a);
            const auto delta=sub(Point2{x,y},a);
            const auto t=std::clamp(dot(delta,edge)/dot(edge,edge),0.,1.);
            const auto remainder=sub(delta,{t*edge[0],t*edge[1]});
            return dot(remainder,remainder);
        };
        const auto& last=outline.back();
        double closest=distanceSquared({last.bounds[0],last.y},{last.bounds[1],last.y});
        for (std::size_t i=1;i<outline.size();++i) {
            const auto& a=outline[i-1];
            const auto& b=outline[i];
            for (std::size_t side=0;side<2;++side)
                closest=std::min(closest,distanceSquared({a.bounds[side],a.y},{b.bounds[side],b.y}));
        }
        return std::sqrt(closest);
    }
    double depth(Point2 p, double original) const {
        const double outside=std::max(0.,distanceToNeck(p)-.15*radius);
        // Bound the depth change away from the painted neck in every
        // direction, including where the lower collar flares to the sides.
        const double ramp=.5*radius;
        const double rise=outside<ramp ? outside*outside/(2.*ramp) : outside-.5*ramp;
        const double limit=std::lerp(topDepth,baseDepth,head_surface::ease(station(p)/height))+.70*rise;
        return std::min(original,limit);
    }
};

void fitNeckSurface(Json& surface, const NeckSurface& neck, const auto& depthAt,
                    const Json* skin=nullptr) {
    const auto frame=ngRigNumbers(at(surface,"parent_to_root"));
    const Point2 origin{frame[2],frame[5]};
    const auto oldXs=ngRigNumbers(at(surface,"xs")), oldYs=ngRigNumbers(at(surface,"ys"));
    const auto oldDepths=ngRigNumbers(at(surface,"depth_model_units"));
    auto xs=oldXs.duplicate(), ys=oldYs.duplicate();
    const auto add=[&](compat::Slice<double>& axis,double value) {
        const auto bounds=std::ranges::minmax_element(axis);
        if (value>*bounds.min && value<*bounds.max &&
            std::ranges::none_of(axis,[&](double existing) {return std::abs(existing-value)<.015*neck.radius;}))
            axis.append(value);
    };
    if (skin) {
        // Sample the actual parent Grid's field at the neck, using its rows
        // and columns so the child Grid does not smooth across that contact.
        const auto skinFrame=ngRigNumbers(at(*skin,"parent_to_root"));
        const double reach=2.5*neck.radius;
        for (const auto x : ngRigNumbers(at(*skin,"xs"))) {
            const double world=x+skinFrame[2];
            if (std::abs(world-neck.top[0])<reach) add(xs,world-origin[0]);
        }
        const double bottom=neck.top[1]+neck.outline.back().y-dot(neck.top,neck.down);
        for (const auto y : ngRigNumbers(at(*skin,"ys"))) {
            const double world=y+skinFrame[5];
            if (world>=neck.top[1]-neck.radius && world<=bottom+reach) add(ys,world-origin[1]);
        }
    } else {
        const auto across=neck.across();
        const double first=dot(neck.top,neck.down);
        const double last=neck.outline.back().y;
        // Resolve the curved collar edge throughout the painted neck. A
        // single cell across the lower flare interpolates from the chest.
        const double length=last-neck.outline.front().y;
        const auto segments=static_cast<std::size_t>(std::clamp(std::ceil(length/(.4*neck.radius)),1.,24.));
        for (std::size_t i=1;i<segments;++i) {
            const double along=std::lerp(neck.outline.front().y,last,static_cast<double>(i)/segments);
            const auto row=head_surface::sample(neck.outline,along);
            add(ys,std::midpoint(row[0],row[1])*across[1]+along*neck.down[1]-origin[1]);
        }
        for (const double along : {first,first+.5*neck.height,first+neck.height,
                std::midpoint(first+neck.height,last),last,last+.65*neck.radius,last+1.5*neck.radius}) {
            const auto row=head_surface::sample(neck.outline,along);
            const double center=std::midpoint(row[0],row[1]);
            add(ys,center*across[1]+along*neck.down[1]-origin[1]);
            for (const double lateral : {row[0]-.7*neck.radius,row[0],center,row[1],row[1]+.7*neck.radius})
                add(xs,lateral*across[0]+along*neck.down[0]-origin[0]);
        }
    }
    std::ranges::sort(xs);
    std::ranges::sort(ys);
    compat::Slice<Point2> points;
    compat::Slice<double> depths;
    for (const auto y : ys) for (const auto x : xs) {
        const Point2 point{x+origin[0],y+origin[1]};
        points.append(point);
        depths.append(depthAt(point,sample(oldXs,oldYs,oldDepths,{x,y})));
    }
    set(surface,"xs",numbersJson(xs));
    set(surface,"ys",numbersJson(ys));
    set(surface,"points",ngRigPointsJson(points));
    set(surface,"depth_model_units",numbersJson(depths));
}

}
Json ngRigRegisterProgram(Json program, Json observation) {
    enforce(detail::registeredResourceDigest()=="C7DA02A179F7B5223CA9D0892B8D50329B62CDC8F71E31799C342A1D5DD01AF7",
        "Embedded anatomical template differs from the original registered resource",196);
    auto common = json::ngParseAutoRigJson(
        compat::RetainedString::fromStaticView(detail::registeredResource()));
    enforce(at(common,"template_count").as_int64()==1 && !at(common,"character_selection").as_bool(),
        "Expected one common anatomical template",199);
    detail::RegisteredStringAA<Json> bones;
    for (auto bone : at(at(program,"scaffold"),"bones").sourceArrayValue()) bones[at(bone,"id").as_string()]=bone;
    auto get = [&](std::string_view name,std::string_view end="head") -> Point2 {
        auto p=ngRigNumbers(at(aa(bones,name,202),end)); return {indexed(p,0,202),indexed(p,1,202)};
    };
    auto pelvis=get("Pelvis"), neck=get("Neck"), vertical=sub(pelvis,neck);
    const auto torso=norm(vertical); auto down=vertical; down[0]/=torso; down[1]/=torso;
    Point2 across={down[1],-down[0]};
    const auto upperArmLeft = get("UpperArm.L");
    const auto upperArmRight = get("UpperArm.R");
    const auto width=std::abs(dot(sub(upperArmLeft,upperArmRight),across));
    const double inf=std::numeric_limits<double>::infinity();
    std::array<double,4> faceBounds={inf,inf,-inf,-inf};
    detail::RegisteredUlongAA<Json> materials;
    for(auto m:at(observation,"materials").sourceArrayValue()) {
        materials[ngRigUnsigned(at(m,"uuid"))]=m;
        if(!at(m,"static").as_bool() && at(m,"role").as_string().view()=="face") {
            auto b=ngRigNumbers(at(m,"bounds"));
            for(std::size_t i=0;i<2;++i) faceBounds[i]=dmin(faceBounds[i],indexed(b,i,212));
            for(std::size_t i=0;i<2;++i) faceBounds[i+2]=dmax(faceBounds[i+2],indexed(b,i+2,213));
        }
    }
    detail::RegisteredStringAA<ChartFrame> frames;
    frames[literalKey("body")]={pelvis,{across[0]*width,vertical[0],across[1]*width,vertical[1]}};
    frames[literalKey("head")]={{(faceBounds[0]+faceBounds[2])/2,(faceBounds[1]+faceBounds[3])/2},
        {faceBounds[2]-faceBounds[0],0.,0.,faceBounds[3]-faceBounds[1]}};
    detail::RegisteredStringAA<Landmarks> landmarks;
    landmarks[literalKey("head")]=ngRigFacialLandmarks(observation);
    for(auto name:compat::Slice<core::settings::SettingsString>{
            literalKey("Pelvis"),literalKey("Spine"),literalKey("Chest"),literalKey("Neck")})
        landmarks[literalKey("body")][lowerString(name)]=get(name.view());
    for(auto side:compat::Slice<core::settings::SettingsString>{literalKey("L"),literalKey("R")}) {
        const auto suffix=lowerString(side);
        landmarks[literalKey("body")][joinEnforceMessage("shoulder_",suffix.view())]=
            get(joinEnforceMessage("UpperArm.",side.view()));
        landmarks[literalKey("body")][joinEnforceMessage("hip_",suffix.view())]=
            get(joinEnforceMessage("Thigh.",side.view()));
        for(auto family:compat::Slice<core::settings::SettingsString>{literalKey("arm"),literalKey("leg")}) {
            const auto proximal=family.view()=="arm"?literalKey("UpperArm"):literalKey("Thigh");
            const auto joint=family.view()=="arm"?literalKey("Forearm"):literalKey("Shin");
            const auto distal=family.view()=="arm"?literalKey("Hand"):literalKey("Foot");
            const auto boneName=[&](core::settings::SettingsString name) {
                return joinEnforceMessage(joinEnforceMessage(name.view(),"."),side.view());
            };
            auto start=get(boneName(proximal)), axis=sub(get(boneName(distal)),start), direction=axis;
            const auto length=norm(axis); direction[0]/=length; direction[1]/=length;
            Point2 right={direction[1],-direction[0]};
            const auto region=core::settings::SettingsString(
                joinEnforceMessage(joinEnforceMessage(family.view(),"/"),suffix.view()));
            frames[region]={start,{right[0]*torso,axis[0],right[1]*torso,axis[1]}};
            landmarks[region]={{literalKey("root"),start},{literalKey("joint"),get(boneName(joint))},
                {literalKey("end"),get(boneName(distal))},{literalKey("tip"),get(boneName(distal),"tail")}};
        }
    }
    auto hipL=get("Thigh.L"),hipR=get("Thigh.R");
    landmarks[literalKey("body")][literalKey("pelvis")]={(hipL[0]+hipR[0])/2,(hipL[1]+hipR[1])/2};
    const auto semanticCharts = at(common,"semantic_charts");
    for(const auto& member:semanticCharts.sourceObjectRef()) {
        auto& frame=aa(frames,member.key(),241);
        const auto spec=member.value();
        const auto& observed=aa(landmarks,member.key(),241);
        try {
            frame.install(spec,observed);
        } catch (const compat::ThrowableException& error) {
            throw compat::ThrowableException(contracts::detail::copyContractMessage(
                std::string(member.key())+": "+std::string(error.msg.view())), registeredSourceFile(), 241);
        }
    }
    for(auto& [name,bone]:bones) set(bone,"pose_origin_z",ngRigNumber(at(at(common,"bone_z"),name.view()))*torso);
    const auto clavicleLeft = ngRigNumber(at(aa(bones,"Clavicle.L",243),"pose_origin_z"));
    const auto clavicleRight = ngRigNumber(at(aa(bones,"Clavicle.R",244),"pose_origin_z"));
    set(aa(bones,"Chest",243),"pose_origin_z",dmin(clavicleLeft,clavicleRight));
    for(auto spec:at(common,"support_bones").sourceArrayValue()) {
        auto f=aa(frames,at(spec,"frame").as_string().view(),246); auto head=f.fromFrame(ngRigPoint(at(spec,"head"))),tail=f.fromFrame(ngRigPoint(at(spec,"tail")));
        auto z=ngRigNumbers(at(spec,"rest_z")); double pose=ngRigNumber(at(spec,"pose_origin_z"))*torso;
        if(!at(spec,"head_anchor").is_null()) {
            auto anchor=get(at(spec,"head_anchor").as_string().view()),delta=sub(anchor,head); head=anchor;
            tail={tail[0]+delta[0],tail[1]+delta[1]};
            pose=ngRigNumber(at(aa(bones,at(spec,"head_anchor").as_string().view(),252),"pose_origin_z"));
        }
        bones[at(spec,"id").as_string()]=object({objectField("id",at(spec,"id")),
            objectField("head",array({head[0],head[1],indexed(z,0,254)*torso})),
            objectField("tail",array({tail[0],tail[1],indexed(z,1,255)*torso})),
            objectField("rest_roll",at(spec,"rest_roll")),objectField("pose_origin_z",pose)});
    }
    SettingsJsonArray ordered;
    for(auto row:at(common,"support_skeleton").sourceArrayValue()) {
        auto bone=aa(bones,at(row,"bone").as_string().view(),259);
        for(auto key:{literalKey("parent"),literalKey("lock_to_root"),literalKey("allow_parent_to_targets")})
            set(bone,key,at(row,key.view()));
        ordered.append(bone);
    }
    SettingsJsonObject scaffoldOwner;
    auto& scaffold = program.sourceIndexReference("scaffold",scaffoldOwner);
    set(scaffold,"bones",ordered);
    SettingsJsonArray drivers;
    const auto options = contracts::ngRigGet(observation, literalKey("options"), Json{});
    const auto headYaw = options.is_object()
        ? contracts::ngRigGet(options, literalKey("head_yaw_degrees"), Json{})
        : Json{};
    const double headYawDegrees = headYaw.is_null() ? defaultHeadYawDegrees : ngRigNumber(headYaw);
    enforce(headYawDegrees > 0. && headYawDegrees < 90.,
        "Head yaw must be between 0 and 90 degrees", 265);
    for(auto curve:at(common,"bone_curves").sourceArrayValue()) {
        enforce(at(curve,"interpolation").as_string().view()=="Linear","Unsupported common template interpolation",265);
        auto xs=ngRigNumbers(at(at(curve,"axes"),std::size_t{0}));
        auto ys=ngRigNumbers(at(at(curve,"axes"),std::size_t{1}));
        SettingsJsonArray values; const auto unit=at(curve,"units").as_string();
        enforce(unit.view()=="torso_length" || unit.view()=="radians","Unsupported common bone curve unit",268);
        const auto parameter = at(curve,"parameter");
        const auto bone = at(curve,"bone");
        const auto property = at(curve,"property");
        if (parameter.as_string().view()=="Face::Roll" && bone.as_string().view()=="Head" &&
            property.as_string().view()=="transform.r.z") continue;
        const bool sharedBodyYaw = parameter.as_string().view() == "Body::Yaw-Pitch" &&
            bone.as_string().view() == "Spine" && property.as_string().view() == "transform.r.y";
        double scale = sharedBodyYaw ? .5 : (unit.view()=="torso_length" ? torso : 1.);
        if (parameter.as_string().view() == "Face::Yaw-Pitch" &&
            bone.as_string().view() == "Head" && property.as_string().view() == "transform.r.y") {
            const auto end = at(at(curve,"values"),xs.size()-1);
            const auto templateMagnitude = std::abs(ngRigNumber(at(end,std::size_t{0})));
            scale = headYawDegrees * std::numbers::pi / (180. * templateMagnitude);
        }
        for(std::size_t i=0;i<xs.size();++i) for(std::size_t j=0;j<ys.size();++j)
            values.append(object({objectField("key",array({indexed(xs,i,269),indexed(ys,j,269)})),
                objectField("value",ngRigNumber(at(at(at(curve,"values"),i),j))*scale)}));
        drivers.append(object({objectField("parameter",parameter),objectField("bone",bone),
            objectField("binding",property),objectField("values",values)}));
        // Pelvis-owned surfaces need yaw too. Spine inherits half of the turn
        // through its parent and contributes the remaining half locally.
        if (sharedBodyYaw)
            drivers.append(object({objectField("parameter",parameter),objectField("bone",literalKey("Pelvis")),
                objectField("binding",property),objectField("values",values)}));
    }
    coupleHeadLookDrivers(drivers);
    set(program,"native_drivers",drivers);
    const auto domains = at(program,"domains").sourceArrayValue();
    const bool hasChestLayers = std::ranges::any_of(domains, [](const auto& domain) {
        return at(domain,"chart").as_string().view().starts_with("chest_volume");
    });
    const bool fitChestDepth = hasChestLayers || contracts::ngRigGet(options,
        literalKey(feminineChestDepthOption), Json(false)).as_bool();
    auto bodyFrame = aa(frames,"body",289);
    const double bodyWidth = std::hypot(bodyFrame.matrix[0],bodyFrame.matrix[2]);
    const auto chestPoint = [&](Point2 p) -> Point2 {
        const auto& m = bodyFrame.matrix;
        return {bodyFrame.origin[0]+m[0]*p[0]+m[1]*p[1],
            bodyFrame.origin[1]+m[2]*p[0]+m[3]*p[1]};
    };
    const auto chestCover = at(at(common,"components"),"topwear/front");
    const auto chestCoverDepth = at(chestCover,"depth");
    const auto chestCoverXs = ngRigNumbers(at(chestCover,"axis_x"));
    const auto chestCoverYs = ngRigNumbers(at(chestCover,"axis_y"));
    const auto chestCoverRelief = ngRigNumbers(at(chestCoverDepth,"relief"));
    const double chestCoverPlane = ngRigNumber(at(chestCoverDepth,"plane_offset"));
    const auto chestBaseDepth = [&](Point2 p) {
        const double base = sample(chestCoverXs,chestCoverYs,chestCoverRelief,p);
        return chestCoverPlane + neutralChestRelief(chestCoverXs,chestCoverYs,chestCoverRelief,p,base);
    };
    detail::RegisteredStringAA<ChestProfile> chestProfiles;
    std::array<std::optional<ChestArc>,2> integratedChest;
    if (fitChestDepth) {
        compat::Slice<Point2> torsoOutline;
        for (const auto& domain : domains) {
            if (at(domain,"chart").as_string().view()!="body" ||
                at(domain,"owner").as_string().view()!="torso") continue;
            for (const auto id : at(domain,"parts").sourceArrayValue()) {
                const auto material = aa(materials,ngRigUnsigned(id),289);
                if (at(material,"role").as_string().view()!="torso" ||
                    material.sourceObjectRef().if_contains("receiver")) continue;
                for (const auto point : ngRigPoints(at(material,"cloud")))
                    torsoOutline.append(bodyFrame.affineTo(point));
            }
        }
        const auto torsoRows = head_surface::outlineRows(torsoOutline,head_surface::Frame{},.008);
        const auto sizeRelief = [&](Point2 center, Point2 span, double height,bool positive) {
            const double width=(span[1]-span[0])*bodyWidth/torso;
            const double offset=std::abs(center[0])*bodyWidth/torso;
            double overhang = 0.;
            if (!torsoRows.empty() && center[1]>=torsoRows.front().y && center[1]<=torsoRows.back().y) {
                const auto torsoSpan=head_surface::sample(torsoRows,center[1]);
                const double excess=positive ? span[1]-torsoSpan[1] : torsoSpan[0]-span[0];
                overhang=std::max(0.,excess)*bodyWidth/torso;
            }
            return projectedChestRelief(width,height,offset,overhang);
        };
        if (!hasChestLayers) {
            const double shoulderY=std::midpoint(bodyFrame.affineTo(upperArmLeft)[1],
                bodyFrame.affineTo(upperArmRight)[1]);
            const double chestY=bodyFrame.affineTo(get("Chest"))[1];
            const double spineY=bodyFrame.affineTo(get("Spine"))[1];
            const double top=std::lerp(shoulderY,chestY,.20);
            const double bottom=std::lerp(chestY,spineY,.36);
            std::vector<head_surface::Row> bestRows;
            const auto fitRows = [&](const std::vector<head_surface::Row>& outline) {
                std::vector<head_surface::Row> rows;
                if (!(top<chestY && chestY<bottom)) return rows;
                for (const auto& row : outline) {
                    if (row.y<top || row.y>bottom || row.bounds[0]>=-.12 || row.bounds[1]<=.12 ||
                        row.bounds[1]-row.bounds[0]>1.6) continue;
                    rows.push_back(row);
                }
                if (rows.size()<5 || rows.front().y>std::lerp(top,bottom,.25) ||
                    rows.back().y<std::lerp(top,bottom,.75) ||
                    std::adjacent_find(rows.begin(),rows.end(),[&](const auto& a,const auto& b) {
                        return b.y-a.y>.30*(bottom-top);
                    })!=rows.end()) rows.clear();
                return rows;
            };
            // Pick a continuous front garment outline in the chest band. A
            // broad box alone can also describe a cape, sleeve, or accessory.
            compat::Slice<double> bestOrder;
            for (const auto& domain : domains) {
                if (at(domain,"chart").as_string().view()!="topwear_front" ||
                    at(domain,"owner").as_string().view()!="torso") continue;
                for (const auto& id : at(domain,"parts").sourceArrayValue()) {
                    const auto material=aa(materials,ngRigUnsigned(id),289);
                    if (material.sourceObjectRef().if_contains("receiver")) continue;
                    auto outline=ngRigPoints(at(material,"cloud"));
                    for (auto& p : outline) p=bodyFrame.affineTo(p);
                    auto rows=fitRows(head_surface::outlineRows(outline,head_surface::Frame{},.008));
                    if (rows.empty()) continue;
                    auto order=ngRigNumbers(ngRigGet(material,literalKey("draw_order_zsort_path"),
                        Json(SettingsJsonArray{})));
                    // Smaller zSort is in front. Use coverage for tied paths.
                    if (bestRows.empty() || std::ranges::lexicographical_compare(order,bestOrder) ||
                        (std::ranges::equal(order,bestOrder) && rows.size()>bestRows.size())) {
                        bestRows=std::move(rows);
                        bestOrder=std::move(order);
                    }
                }
            }
            if (bestRows.empty()) bestRows=fitRows(torsoRows);
            if (!bestRows.empty()) {
                for (std::size_t side=0;side<integratedChest.size();++side) {
                    const bool positive=side==1;
                    std::vector<head_surface::Row> rows;
                    for (const auto& row : bestRows) {
                        const double outer=(head_surface::sample(bestRows,row.y-.025)[side]+
                            2.*row.bounds[side]+head_surface::sample(bestRows,row.y+.025)[side])*.25;
                        rows.push_back({row.y,positive ? Point2{0.,outer} : Point2{outer,0.}});
                    }
                    const auto span=head_surface::sample(rows,chestY);
                    const Point2 center{std::midpoint(span[0],span[1]),chestY};
                    integratedChest[side]=ChestArc{center,top,bottom,std::move(rows),positive,0.,
                        sizeRelief(center,span,bottom-top,positive)};
                }
            }
        }
        for (const auto& domain : domains) {
            const auto chart = at(domain,"chart").as_string().view();
            if (!chart.starts_with("chest_volume")) continue;
            auto frame = bodyFrame;
            std::array<double,4> fitted{inf,inf,-inf,-inf};
            compat::Slice<Point2> primaryOutline;
            double primaryArea = 0.;
            for (const auto id : at(domain,"parts").sourceArrayValue()) {
                const auto material = aa(materials,ngRigUnsigned(id),289);
                if (material.sourceObjectRef().if_contains("receiver")) continue;
                auto outline = ngRigPoints(at(material,"cloud"));
                std::array<double,4> bounds{inf,inf,-inf,-inf};
                for (auto& point : outline) {
                    point=frame.affineTo(point);
                    bounds[0]=std::min(bounds[0],point[0]); bounds[1]=std::min(bounds[1],point[1]);
                    bounds[2]=std::max(bounds[2],point[0]); bounds[3]=std::max(bounds[3],point[1]);
                }
                if (bounds[2]<=bounds[0] || bounds[3]<=bounds[1]) continue;
                const double area = (bounds[2]-bounds[0])*(bounds[3]-bounds[1]);
                if (area > primaryArea) {
                    primaryArea=area;
                    primaryOutline=std::move(outline);
                    fitted=bounds;
                }
            }
            ChestProfile profile;
            profile.hasLeft = chart != "chest_volume:l";
            profile.hasRight = chart != "chest_volume:r";
            if (fitted[2] > fitted[0] && fitted[3] > fitted[1]) {
                const double center = std::midpoint(fitted[0],fitted[2]);
                const double height = fitted[3]-fitted[1];
                const double y = fitted[1]+.53*height;
                const bool joined = profile.hasLeft && profile.hasRight;
                const double half = (fitted[2]-fitted[0])*(joined ? .25 : .5);
                profile.left=frame.toFrame(chestPoint({center-(joined ? half : 0.),y}));
                profile.right=frame.toFrame(chestPoint({center+(joined ? half : 0.),y}));
                profile.radius={half*1.12,.47*height};
                profile.fallbackRelief=projectedChestRelief(2.*half*bodyWidth/torso,height,
                    (joined ? half : std::abs(center))*bodyWidth/torso,0.);
                const double splitX = joined ? std::clamp(0.,fitted[0]+half,fitted[2]-half) : 0.;
                const auto fitArc = [&](bool positive) {
                    auto arc=fitChestArc(primaryOutline,splitX,positive,joined);
                    if (arc) {
                        const auto span=head_surface::sample(arc->rows,arc->center[1]);
                        const double height=arc->rows.back().y-arc->rows.front().y;
                        const auto point=frame.toFrame(chestPoint(arc->center));
                        arc->crestDepth=chestBaseDepth(point)+sizeRelief(arc->center,span,height,positive);
                    }
                    return arc;
                };
                if (profile.hasLeft) {
                    profile.leftArc=fitArc(false);
                }
                if (profile.hasRight) {
                    profile.rightArc=fitArc(true);
                }
            }
            chestProfiles[at(domain,"id").as_string()] = profile;
        }
    }
    ChestPair layeredChest;
    for (const auto& entry : chestProfiles) {
        if (entry.second.leftArc) layeredChest.left = &*entry.second.leftArc;
        if (entry.second.rightArc) layeredChest.right = &*entry.second.rightArc;
    }
    const ChestPair integratedPair{integratedChest[0] ? &*integratedChest[0] : nullptr,
        integratedChest[1] ? &*integratedChest[1] : nullptr};
    const auto integratedReliefAt = [&](Point2 p) {
        if (!integratedPair) return 0.;
        const auto weights = integratedPair.weights(bodyFrame.affineTo(p));
        return weights[0]*integratedPair.left->relief + weights[1]*integratedPair.right->relief;
    };
    std::array<double,4> extent={inf,inf,-inf,-inf}; detail::RegisteredStringAA<Json> registered;
    for(auto domain:domains) {
        auto carrier=at(at(program,"carriers"),std::size_t{0});
        for(auto c:at(program,"carriers").sourceArrayValue()) {
            const auto carrierId=at(c,"domain_id").as_string();
            const auto domainId=at(domain,"id").as_string();
            if(carrierId.view()==domainId.view()) { carrier=c; break; }
        }
        const auto owner=at(domain,"owner").as_string();
        const auto chart = at(domain,"chart").as_string();
        const bool chestLayer = chart.view().starts_with("chest_volume");
        const bool chestAttachment = chart.view()=="attachment:chest";
        const bool splitCover = hasChestLayers &&
            (chart.view()=="topwear_front" || chestAttachment);
        const bool integratedCover = integratedChest.front().has_value() && owner.view()=="torso" &&
            (chart.view()=="body" || chart.view()=="topwear_front" || chestAttachment);
        std::vector<ChestProfile> profiles;
        if (chestLayer) profiles.push_back(aa(chestProfiles,at(domain,"id").as_string().view(),289));
        else if (splitCover) {
            for (const auto& entry : chestProfiles) profiles.push_back(entry.second);
        }
        bool bilateral=owner.view()=="arm:both" || owner.view()=="leg:both";
        const std::string_view family=owner.view().starts_with("arm:")?"arm":"leg";
        const auto role=bilateral?core::settings::SettingsString(joinEnforceMessage(family,"/r")):
            componentRole(domain);
        enforceLazy(at(common,"components").sourceObjectRef().if_contains(role.view())!=nullptr,
            [&] { return joinEnforceMessage("Missing common template surface: ", role.view()); },282);
        auto component=at(at(common,"components"),role.view());
        enforce(at(component,"orientation_accepted").as_bool() && at(component,"deformations").sourceObjectRef().empty(),"Invalid common template surface authority",284);
        auto f=aa(frames,at(component,"frame").as_string().view(),286); Point2 origin=bilateral?Point2{0.,0.}:f.origin;
        std::array<double,4> bounds={inf,inf,-inf,-inf};
        for(auto id:at(domain,"parts").sourceArrayValue()) { auto b=ngRigNumbers(at(aa(materials,ngRigUnsigned(id),289),"bounds"));
            for(std::size_t i=0;i<2;++i) bounds[i]=dmin(bounds[i],indexed(b,i,290)-origin[i]);
            for(std::size_t i=0;i<2;++i) bounds[i+2]=dmax(bounds[i+2],indexed(b,i+2,291)-origin[i]);
        }
        const auto bodyHeight=ngRigNumber(at(at(program,"scaffold"),"body_height"));
        const auto paddingRatio=ngRigNumber(at(templates::ngRigHumanoidPrior(),"bounds_padding_body_height"));
        const auto padding=bodyHeight*paddingRatio;
        bounds[0]-=padding; bounds[1]-=padding; bounds[2]+=padding; bounds[3]+=padding;
        std::size_t nx=0,ny=0;
        auto resolution=[&](Json c) {
            for(auto r:at(c,"source_resolution").sourceArrayValue()) {
                nx=std::max(nx,static_cast<std::size_t>(ngRigUnsigned(at(r,std::size_t{0}))));
                ny=std::max(ny,static_cast<std::size_t>(ngRigUnsigned(at(r,std::size_t{1}))));
            }
        };
        resolution(component);
        // Authored local depth detail can require more samples than the reference mesh.
        if (component.sourceObjectRef().if_contains("sampling_resolution")) {
            auto requested = ngRigNumbers(at(component,"sampling_resolution"));
            nx = std::max(nx,static_cast<std::size_t>(requested[0]));
            ny = std::max(ny,static_cast<std::size_t>(requested[1]));
        }
        if(bilateral) {
            resolution(at(at(common,"components"),joinEnforceMessage(family,"/l")));
            nx*=2;
        }
        compat::Slice<double> ax,ay;
        if(!bilateral) for(auto label:at(component,"vertex_landmarks").sourceArrayValue()) {
            const auto frameName=at(component,"frame").as_string();
            const auto& frameLandmarks=aa(landmarks,frameName.view(),307);
            const auto landmarkName=label.as_string();
            auto p=sub(aa(frameLandmarks,landmarkName.view(),307),origin);
            if(p[0]>=bounds[0] && p[0]<=bounds[2] && p[1]>=bounds[1] && p[1]<=bounds[3]) { ax.append(p[0]); ay.append(p[1]); }
        }
        const auto anchorChestPoint = [&](Point2 world, compat::Slice<double>& xAnchors,
                compat::Slice<double>& yAnchors) {
            const auto p = sub(world,origin);
            if (p[0]>bounds[0] && p[0]<bounds[2]) xAnchors.append(p[0]);
            if (p[1]>bounds[1] && p[1]<bounds[3]) yAnchors.append(p[1]);
        };
        const auto anchorSaddle = [&](const ChestPair& pair, compat::Slice<double>& xAnchors,
                compat::Slice<double>& yAnchors) {
            if (!pair) return;
            const double top = std::max(pair.left->top,pair.right->top);
            const double bottom = std::min(pair.left->bottom,pair.right->bottom);
            if (top>=bottom) return;
            for (const double t : {.25,.5,.75}) {
                const double y = std::lerp(top,bottom,t);
                const auto l = head_surface::sample(pair.left->rows,y);
                const auto r = head_surface::sample(pair.right->rows,y);
                const double saddle = std::midpoint(l[1],r[0]);
                for (const double x : {std::midpoint(pair.left->sectionCenter(l),saddle),
                        saddle,std::midpoint(saddle,pair.right->sectionCenter(r))})
                    anchorChestPoint(chestPoint({x,y}),xAnchors,yAnchors);
            }
        };
        const bool useLayeredPair = (chestLayer || splitCover) && static_cast<bool>(layeredChest);
        if (useLayeredPair) anchorSaddle(layeredChest,ax,ay);
        for (const auto& profile : profiles) {
            const auto left = profile.leftArc ? chestPoint(profile.leftArc->center) : f.fromFrame(profile.left);
            const auto right = profile.rightArc ? chestPoint(profile.rightArc->center) : f.fromFrame(profile.right);
            if (profile.hasLeft) anchorChestPoint(left,ax,ay);
            if (profile.hasRight) anchorChestPoint(right,ax,ay);
            if (profile.hasLeft && profile.hasRight)
                anchorChestPoint({std::midpoint(left[0],right[0]),std::midpoint(left[1],right[1])},ax,ay);
        }
        auto xs=anchoredAxis(bounds[0],bounds[2],nx,ax),ys=anchoredAxis(bounds[1],bounds[3],ny,ay);
        // Keep the original validation reads even though evaluation below reads each current component again.
        auto cx=ngRigNumbers(at(component,"axis_x")),cy=ngRigNumbers(at(component,"axis_y"));
        auto relief=ngRigNumbers(at(at(component,"depth"),"relief"));
        auto unit=at(at(component,"depth"),"units").as_string().view()=="face width"?faceBounds[2]-faceBounds[0]:torso;
        (void)cx; (void)cy; (void)relief; (void)unit;
        compat::Slice<double> depths; compat::Slice<Point2> points;
        for(auto y:ys) for(auto x:xs) {
            Point2 p={x+origin[0],y+origin[1]}; points.append(p); double depth=0,total=0;
            const auto sides=bilateral?
                compat::Slice<core::settings::SettingsString>{literalKey("r"),literalKey("l")}:
                compat::Slice<core::settings::SettingsString>{literalKey("")};
            for(auto side:sides) {
                auto current=side.empty()?component:
                    at(at(common,"components"),joinEnforceMessage(joinEnforceMessage(family,"/"),side.view()));
                auto field=aa(frames,at(current,"frame").as_string().view(),319); double weight=1;
                if(bilateral) {
                    const auto suffix=side.view()=="r"?literalKey("R"):literalKey("L");
                    const auto names=family=="arm"?
                        compat::Slice<core::settings::SettingsString>{
                            literalKey("UpperArm"),literalKey("Forearm"),literalKey("Hand")}:
                        compat::Slice<core::settings::SettingsString>{
                            literalKey("Thigh"),literalKey("Shin"),literalKey("Foot")};
                    const auto boneName=[&](std::size_t index) {
                        const auto name=indexed(names,index,index==2?324:323);
                        return joinEnforceMessage(joinEnforceMessage(name.view(),"."),suffix.view());
                    };
                    compat::Slice<Point2> line{
                        get(boneName(0)),get(boneName(1)),get(boneName(2)),get(boneName(2),"tail")};
                    double distance=inf;
                    for(std::size_t i=0;i<3;++i) {
                        const auto next=indexed(line,i+1,327),previous=indexed(line,i,327);
                        const auto axis=sub(next,previous);
                        const auto t=clamp(dot(sub(p,indexed(line,i,327)),axis)/dot(axis,axis),0.,1.);
                        distance=dmin(distance,norm({p[0]-indexed(line,i,328)[0]-t*axis[0],
                            p[1]-indexed(line,i,328)[1]-t*axis[1]}));
                    }
                    auto squared=dmax(distance,torso*.002); squared*=squared; weight=1/(squared*squared);
                }
                const auto currentUnit=at(at(current,"depth"),"units").as_string().view()=="face width"?faceBounds[2]-faceBounds[0]:torso;
                const auto planeOffset = ngRigNumber(at(at(current,"depth"),"plane_offset"));
                const auto fieldXs = ngRigNumbers(at(current,"axis_x"));
                const auto fieldYs = ngRigNumbers(at(current,"axis_y"));
                const auto fieldRelief = ngRigNumbers(at(at(current,"depth"),"relief"));
                const auto framePoint = field.toFrame(p);
                auto sampled = sample(fieldXs,fieldYs,fieldRelief,framePoint);
                if (role.view() == "torso" || role.view() == "topwear/front") {
                    sampled = neutralChestRelief(fieldXs, fieldYs, fieldRelief, framePoint, sampled);
                }
                auto surfaceDepth = (planeOffset + sampled) * currentUnit;
                double chestRelief = 0.;
                const auto chestLocal = bodyFrame.affineTo(p);
                if (useLayeredPair) {
                    const auto weights = layeredChest.weights(chestLocal);
                    const double clearance = chestAttachment ? .006 : 0.;
                    const double left = (layeredChest.left->crestDepth+clearance)*currentUnit;
                    const double right = (layeredChest.right->crestDepth+clearance)*currentUnit;
                    // Evaluate both volumes against the same base. Sequential
                    // interpolation lets the last lobe overwrite the saddle.
                    surfaceDepth += (weights[0]*(left-surfaceDepth)+weights[1]*(right-surfaceDepth)) /
                        std::max(1.,weights[0]+weights[1]);
                } else for (const auto& profile : profiles) {
                    chestRelief+=profile.fallbackReliefAt(framePoint);
                    for (const auto* arc : {&profile.leftArc,&profile.rightArc}) {
                        if (!*arc) continue;
                        const double weight=(*arc)->blendAt(chestLocal);
                        const double clearance=splitCover && chestAttachment ? .006 : 0.;
                        // Blend to a common crest so the underlying torso slope
                        // cannot pull the fitted peak toward the sternum.
                        surfaceDepth=std::lerp(surfaceDepth,((*arc)->crestDepth+clearance)*currentUnit,weight);
                    }
                }
                if (chestRelief > 0. && splitCover && chestAttachment) {
                    // Follow the same underlying surface where the straps pass
                    // over the bust, and blend back to their own field at its edge.
                    const double cover = chestBaseDepth(framePoint);
                    surfaceDepth = std::lerp(surfaceDepth,(cover+.006)*currentUnit,
                        head_surface::ease(chestRelief/.035));
                }
                surfaceDepth += chestRelief * currentUnit;
                const auto& boneDepths=at(common,"bone_z");
                const auto originName=at(at(current,"depth"),"origin").as_string();
                const auto originDepth=ngRigNumber(at(boneDepths,originName.view()));
                depth += weight * (surfaceDepth + originDepth * torso);
                total+=weight;
            }
            depths.append(depth/total);
        }
        if (integratedCover && integratedPair) {
            // Subdivide the sampled surface so the chest peaks are represented
            // without redistributing the original samples at the waist or shoulders.
            auto xAnchors=xs.duplicate(), yAnchors=ys.duplicate();
            const auto anchor = [&](Point2 p) { anchorChestPoint(chestPoint(p),xAnchors,yAnchors); };
            for (const auto& side : integratedChest) {
                const auto& arc=*side;
                const auto span=head_surface::sample(arc.rows,arc.center[1]);
                anchor({span[arc.positiveSide ? 1 : 0],arc.center[1]});
                anchor(arc.center);
                for (const double y : {arc.top,std::midpoint(arc.top,arc.center[1]),
                        std::midpoint(arc.center[1],arc.bottom),arc.bottom})
                    anchor({arc.center[0],y});
            }
            anchor({0.,integratedChest.front()->center[1]});
            anchorSaddle(integratedPair,xAnchors,yAnchors);
            auto refinedXs=anchoredAxis(bounds[0],bounds[2],0,xAnchors);
            auto refinedYs=anchoredAxis(bounds[1],bounds[3],0,yAnchors);
            compat::Slice<Point2> refinedPoints;
            compat::Slice<double> refinedDepths;
            for (double y : refinedYs) for (double x : refinedXs) {
                const Point2 p{x+origin[0],y+origin[1]};
                refinedPoints.append(p);
                // Use one additive field for the body, cloth, and its attachments.
                refinedDepths.append(sample(xs,ys,depths,{x,y})+integratedReliefAt(p)*torso);
            }
            xs=std::move(refinedXs); ys=std::move(refinedYs);
            points=std::move(refinedPoints); depths=std::move(refinedDepths);
        }
        set(carrier,"xs",numbersJson(xs)); set(carrier,"ys",numbersJson(ys)); set(carrier,"points",ngRigPointsJson(points));
        set(carrier,"parent_to_root",array({1.,0.,origin[0],0.,1.,origin[1]}));
        set(carrier,"bounds",array({bounds[0]+origin[0],bounds[1]+origin[1],bounds[2]+origin[0],bounds[3]+origin[1]}));
        set(carrier,"depth_model_units",numbersJson(depths));
        set(carrier,"reference_component",bilateral?
            core::settings::SettingsString(joinEnforceMessage(family,"/both")):(chestLayer ? chart : role));
        if(auto binding=component.sourceObjectRef().if_contains("bone_binding");binding && !bilateral) {
            set(carrier,"bones",at(*binding,"bones")); set(carrier,"bone_influence_rule",at(*binding,"influence_rule"));
        } else if ((splitCover || integratedCover) && chestAttachment) {
            set(carrier,"bones",array({literalKey("Pelvis"),literalKey("Spine"),literalKey("Chest"),
                literalKey("Neck")}));
        }
        auto b=ngRigNumbers(at(carrier,"bounds"));
        for(std::size_t i=0;i<2;++i) {
            extent[i]=dmin(extent[i],indexed(b,i,349));
            extent[i+2]=dmax(extent[i+2],indexed(b,i+2,349));
        }
        registered[at(domain,"id").as_string()]=carrier;
    }
    detail::RegisteredStringAA<Json*> byRole;
    for(auto domain:at(program,"domains").sourceArrayValue()) {
        auto& c=aa(registered,at(domain,"id").as_string().view(),354);
        if (at(domain,"chart").as_string().view() != "neck")
            byRole[at(c,"reference_component").as_string()]=&c;
    }
    if(auto body=byRole.find("torso");body!=byRole.end())
        for(auto side:compat::Slice<core::settings::SettingsString>{literalKey("L"),literalKey("R")}) {
        auto arm=byRole.find(joinEnforceMessage("arm/",lowerString(side).view()));
        if(arm==byRole.end()) continue;
        auto shoulder=get(joinEnforceMessage("UpperArm.",side.view())),
            axis=sub(get(joinEnforceMessage("UpperArm.",side.view()),"tail"),shoulder);
        auto fieldAt=[](Json c,Point2 p) {
            const auto matrix = ngRigNumbers(at(c,"parent_to_root"));
            p = sub(p,{indexed(matrix,2,361),indexed(matrix,5,361)});
            const auto xs = ngRigNumbers(at(c,"xs"));
            const auto ys = ngRigNumbers(at(c,"ys"));
            const auto depths = ngRigNumbers(at(c,"depth_model_units"));
            return sample(xs,ys,depths,p);
        };
        const auto bodyZ=fieldAt(*body->second,shoulder),armZ=fieldAt(*arm->second,shoulder);
        compat::Slice<double> weights;
        for(auto p:ngRigPoints(at(*arm->second,"points"))) { auto t=clamp(dot(sub(p,shoulder),axis)/dot(axis,axis),0.,1.); auto remaining=1-t; weights.append((remaining*remaining)*(1+2*t)); }
        auto matrix=ngRigNumbers(at(*arm->second,"parent_to_root")); auto xs=ngRigNumbers(at(*arm->second,"xs")),ys=ngRigNumbers(at(*arm->second,"ys"));
        auto anchor=sample(xs,ys,weights,sub(shoulder,{indexed(matrix,2,370),indexed(matrix,5,370)}));
        enforce(anchor>0,"Arm shoulder is outside its depth field",371);
        auto z=ngRigNumbers(at(*arm->second,"depth_model_units"));
        for(std::size_t i=0;i<z.size();++i) indexed(z,i,373)+=(bodyZ-armZ)*indexed(weights,i,373)/anchor;
        set(*arm->second,"depth_model_units",numbersJson(z));
    }
    const double faceWidth = faceBounds[2]-faceBounds[0];
    std::optional<hair_surface::Shell> hairShell;
    std::vector<contracts::Point3> facialDepthMesh;
    std::vector<head_surface::EyePatch> facialEyes;
    struct SideHairLayer {
        Json* surface;
        compat::Slice<double> drawOrder;
        std::uint64_t sourceOrder;
    };
    std::map<std::string,std::vector<SideHairLayer>> sideLayers;
    const auto torsoComponent=at(at(common,"components"),"torso");
    const auto torsoDepth=at(torsoComponent,"depth");
    const auto torsoXs=ngRigNumbers(at(torsoComponent,"axis_x"));
    const auto torsoYs=ngRigNumbers(at(torsoComponent,"axis_y"));
    const auto torsoRelief=ngRigNumbers(at(torsoDepth,"relief"));
    auto torsoFrame=aa(frames,at(torsoComponent,"frame").as_string().view(),401);
    const double torsoPlane=ngRigNumber(at(torsoDepth,"plane_offset"))+
        ngRigNumber(at(at(common,"bone_z"),at(torsoDepth,"origin").as_string().view()));
    const auto torsoZ = [&](Point2 p) {
        const auto point = torsoFrame.toFrame(p);
        const double reference = sample(torsoXs, torsoYs, torsoRelief, point);
        const double volume = integratedReliefAt(p);
        return torso * (torsoPlane + neutralChestRelief(
            torsoXs, torsoYs, torsoRelief, point, reference) + volume);
    };
    Json neckMaterial, faceMaterial;
    std::size_t faceArea=0;
    for (const auto& material : at(observation,"materials").sourceArrayValue()) {
        if (at(material,"static").as_bool() || at(material,"role").as_string().view()!="neck") continue;
        if (neckMaterial.is_null() || ngRigUnsigned(at(material,"source_order"))<
            ngRigUnsigned(at(neckMaterial,"source_order"))) neckMaterial=material;
    }
    for (const auto& material : at(observation,"materials").sourceArrayValue()) {
        if (at(material,"static").as_bool() || at(material,"role").as_string().view()!="face") continue;
        const auto runs=at(material,"alpha_runs_32").sourceArrayValue();
        std::size_t area=0;
        for (std::size_t i=1;i<runs.size();i+=2) area+=ngRigUnsigned(runs[i]);
        if (area>faceArea) { faceArea=area; faceMaterial=material; }
    }
    const auto face=byRole.find("face");
    const auto& headLandmarks = aa(landmarks, "head", 402);
    const bool pairedEyes = headLandmarks.find("eye_l_outer") != headLandmarks.end() &&
        headLandmarks.find("eye_r_outer") != headLandmarks.end();
    if (pairedEyes && face!=byRole.end() && faceArea>0 && faceWidth>0. && faceBounds[3]>faceBounds[1]) {
        // Fit the common depth frame to the face's chin and the upper neck.
        // All head consumers use this same frame for the anatomical joints.
        const auto field=*face->second;
        const auto frame=ngRigNumbers(at(field,"parent_to_root"));
        const auto depth=ngRigNumbers(at(field,"depth_model_units"));
        const double center=std::midpoint(faceBounds[0],faceBounds[2]);
        const double chinDepth=sample(ngRigNumbers(at(field,"xs")),ngRigNumbers(at(field,"ys")),
            depth,{center-frame[2],faceBounds[3]-frame[5]});
        const auto& sections=head_template::neck;
        const auto contour=observation::ngRigAlphaContour(faceMaterial);
        const auto outline=ngRigPoints(at(contour,"points"));
        double left=inf,right=-inf,top=inf,chin=-inf;
        for (const auto p : outline) {
            left=std::min(left,p[0]); right=std::max(right,p[0]);
            top=std::min(top,p[1]); chin=std::max(chin,p[1]);
        }
        if (!(right>left && chin>top)) {
            left=faceBounds[0]; top=faceBounds[1]; right=faceBounds[2]; chin=faceBounds[3];
        }
        const double w=right-left, h=chin-top;
        const double x=std::midpoint(left,right);
        const auto faceXs=ngRigNumbers(at(field,"xs"));
        const auto faceYs=ngRigNumbers(at(field,"ys"));
        const double faceDet=frame[0]*frame[4]-frame[1]*frame[3];
        const auto sampleFace = [&](Point2 p) {
            const double tx=p[0]-frame[2], ty=p[1]-frame[5];
            if (std::abs(faceDet)<1e-10) return chinDepth;
            return sample(faceXs,faceYs,depth,{(frame[4]*tx-frame[1]*ty)/faceDet,
                (frame[0]*ty-frame[3]*tx)/faceDet});
        };
        const double chinZ=std::isfinite(w) && w>0. ? sampleFace({x,chin}) : chinDepth;
        const double originZ=chinZ-head_template::chinDepth*w;
        const head_template::Fit fit{x,top,w,h,originZ,w};
        auto leftJaw=fit.point(head_template::leftJaw), rightJaw=fit.point(head_template::rightJaw);
        auto leftEar=fit.point(head_template::leftEar), rightEar=fit.point(head_template::rightEar);
        auto crown=fit.point(head_template::crown.front());
        double neckCenter=x, neckWidth=sections.front()[1]*w;
        double neckFront=fit.depth(sections.front()[2]), neckBackDepth=fit.depth(sections.front()[3]);
        const double templateNeckCenterZ=std::midpoint(neckFront,neckBackDepth);
        const double neckHalfDepth=.5*(neckFront-neckBackDepth);
        double neckJunctionY=top+head_surface_reference::nape[1]*h;
        std::optional<contracts::Point3> neckReference;
        if (!neckMaterial.is_null()) {
            const auto neckContour=observation::ngRigAlphaContour(neckMaterial);
            const auto neckOutline=ngRigPoints(at(neckContour,"points"));
            double neckTop=inf, lo=inf, hi=-inf;
            for (const auto p : neckOutline) {
                neckTop=std::min(neckTop,p[1]);
                if (std::abs(p[1]-chin)<.06*w) {lo=std::min(lo,p[0]);hi=std::max(hi,p[0]);}
            }
            if (hi>lo) { neckCenter=std::midpoint(lo,hi); neckWidth=(hi-lo)*.5; }
            const double neckSkin=torsoZ({neckCenter,neckTop+.04*w});
            neckFront=std::min(chinZ-.24*w,neckSkin)-.125*w;
            neckBackDepth=neckSkin-(.125+.37)*w;
            leftJaw[1]=rightJaw[1]=neckTop+.04*w;
            neckJunctionY=leftJaw[1];
            const Point2 neckTopPoint{neckCenter,neckJunctionY};
            const double neckHeight=dot(sub(neck,neckTopPoint),down);
            const double radius=std::min(neckWidth,.30*width);
            const head_surface::Frame neckFrame{{down[1],-down[0]},down};
            auto rows=head_surface::outlineRows(neckOutline,neckFrame,
                ngRigNumber(at(neckContour,"pixel_step")));
            const auto body=byRole.find("torso");
            if (neckHeight>.1*radius && radius>0. && !rows.empty() && body!=byRole.end()) {
                auto& skin=*body->second;
                const auto frame=ngRigNumbers(at(skin,"parent_to_root"));
                const auto xs=ngRigNumbers(at(skin,"xs")), ys=ngRigNumbers(at(skin,"ys"));
                const auto depths=ngRigNumbers(at(skin,"depth_model_units"));
                const auto offset=Point2{frame[2],frame[5]};
                const double shoulderDepth=std::midpoint(sample(xs,ys,depths,sub(upperArmLeft,offset)),
                    sample(xs,ys,depths,sub(upperArmRight,offset)));
                // The shoulder samples describe the outer torso, while the
                // neck joins it further back. Keep the upper neck in front
                // of the fitted nape but behind the base of the neck.
                const double baseDepth=shoulderDepth-.65*radius;
                const double topDepth=std::min(neckFront,baseDepth-.65*radius);
                const NeckSurface profile{neckTopPoint,down,neckHeight,radius,topDepth,
                    baseDepth,std::move(rows)};
                fitNeckSurface(skin,profile,[&](Point2 p,double z) {return profile.depth(p,z);});
                const auto skinFrame=ngRigNumbers(at(skin,"parent_to_root"));
                const auto skinXs=ngRigNumbers(at(skin,"xs")), skinYs=ngRigNumbers(at(skin,"ys"));
                const auto skinDepths=ngRigNumbers(at(skin,"depth_model_units"));
                const double pixel=ngRigNumber(at(neckContour,"pixel_step"));
                double upperLeft=inf, upperRight=-inf;
                for (const auto p : neckOutline)
                    if (std::abs(p[1]-neckJunctionY)<=pixel) {
                        upperLeft=std::min(upperLeft,p[0]);
                        upperRight=std::max(upperRight,p[0]);
                    }
                const Point2 attachment{upperRight>upperLeft ? std::midpoint(upperLeft,upperRight) : neckCenter,
                    neckJunctionY};
                set(program,"neck_pitch_attachment",array({neck[0],neck[1],radius}));
                const double front=sample(skinXs,skinYs,skinDepths,
                    sub(attachment,{skinFrame[2],skinFrame[5]}));
                neckReference=contracts::Point3{attachment[0],attachment[1],front-neckHalfDepth};
                for (const auto& domain : at(program,"domains").sourceArrayValue()) {
                    if (at(domain,"owner").as_string().view()!="torso") continue;
                    const auto chart=at(domain,"chart").as_string().view();
                    if (chart!="topwear_front" && chart!="attachment:chest") continue;
                    auto& surface=aa(registered,at(domain,"id").as_string().view(),401);
                    if (&surface==&skin) continue;
                    fitNeckSurface(surface,profile,[&](Point2 p,double z) {
                        const double above=profile.outline.front().y-dot(p,down);
                        const double distance=profile.distanceToNeck(p);
                        const double weight=(1.-head_surface::ease(above/radius))*
                            (1.-head_surface::ease((distance-.60*radius)/(3.5*radius)));
                        const double depth=sample(skinXs,skinYs,skinDepths,sub(p,{skinFrame[2],skinFrame[5]}));
                        return std::lerp(z,depth,weight);
                    },&skin);
                }
            }
            const auto eyes=aa(landmarks,"head",402);
            double eye=std::midpoint(aa(eyes,"eye_l_outer",402)[1],aa(eyes,"eye_r_outer",402)[1]);
            std::vector<double> irisRows;
            for (const auto& material : at(observation,"materials").sourceArrayValue()) {
                if (at(material,"static").as_bool() ||
                    ngRigString(material,text("feature"),text("")).view()!="iris") continue;
                for (const auto p : ngRigPoints(at(material,"cloud"))) irisRows.push_back(p[1]);
            }
            if (!irisRows.empty()) {
                const auto middle=irisRows.begin()+irisRows.size()/2;
                std::nth_element(irisRows.begin(),middle,irisRows.end());
                eye=*middle;
            }
            // Transfer the relative ear height from the finished mesh.
            // Its lower rows have already been reparameterized at the jaw.
            constexpr double eyeHeight=.60;
            constexpr double earHeight=(head_template::leftEar[1]+head_template::rightEar[1])*.5;
            constexpr double jawHeight=head_template::leftJaw[1];
            leftEar[1]=rightEar[1]=std::lerp(eye,leftJaw[1],(earHeight-eyeHeight)/(jawHeight-eyeHeight));
            const double neckAxis=neckSkin-.185*w;
            const double earZ=std::midpoint(leftEar[2],rightEar[2]);
            leftEar[2]+=neckAxis-earZ;
            rightEar[2]+=neckAxis-earZ;
            const double jawZ=std::midpoint(leftJaw[2],rightJaw[2]);
            leftJaw[2]+=neckSkin-jawZ;
            rightJaw[2]+=neckSkin-jawZ;
        }
        const auto savePoint = [](const contracts::Point3& p) {return array({p[0],p[1],p[2]});};
        contracts::Point3 headOffset{0.,0.,0.};
        const auto eyes=aa(landmarks,"head",402);
        const auto rollBase=neckRollBase(observation,{neckCenter,chin},neck,neckWidth);
        set(program,"neck_roll_base",array({rollBase[0],rollBase[1]}));
        set(program,"neck_roll_top",array({neckCenter,chin}));
        // Register the roll pivot on the skeleton so bone editing and the
        // baked skin use the same center. Preserve Head's separate look pivot.
        auto rollBones=at(scaffold,"bones").sourceArrayValue().duplicate();
        for (auto& bone : rollBones) {
            const auto id=at(bone,"id").as_string().view();
            if (id=="Neck") {
                const auto head=ngRigNumbers(at(bone,"head"));
                set(bone,"head",array({rollBase[0],rollBase[1],head[2]}));
                set(bone,"tail",array({neckCenter,chin,ngRigNumbers(at(bone,"tail"))[2]}));
            }
        }
        set(scaffold,"bones",rollBones);
        const auto eyeCenter = [&](const char* outer, const char* inner) {
            const auto corner=aa(eyes,outer,402);
            const auto other=eyes.find(inner);
            if (other==eyes.end()) return corner;
            return Point2{std::midpoint(corner[0],other->second[0]),std::midpoint(corner[1],other->second[1])};
        };
        const auto leftEye=eyeCenter("eye_l_outer","eye_l_inner"), rightEye=eyeCenter("eye_r_outer","eye_r_inner");
        const auto anatomicalFrame=head_surface::alignedFrame(leftEye,rightEye);
        const auto painted=head_surface::outlineRows(outline,anatomicalFrame,ngRigNumber(at(contour,"pixel_step")));
        const auto eyeRow=anatomicalFrame.local({std::midpoint(leftEye[0],rightEye[0]),
            std::midpoint(leftEye[1],rightEye[1])})[1];
        const auto localFeature = [&](const char* key) -> std::optional<Point2> {
            const auto found=eyes.find(key);
            if (found==eyes.end()) return {};
            return anatomicalFrame.local(found->second);
        };
        head_surface::FacialFeatures faceFeatures{localFeature("nose"),localFeature("mouth"),
            norm(sub(leftEye,rightEye))};
        // The visible aperture defines the socket. A clipped shadow or a long
        // lash can extend well outside that opening on the source canvas.
        std::array<compat::Slice<double>,2> apertureX,apertureY,lidX,lidY;
        for (const auto& material : at(observation,"materials").sourceArrayValue()) {
            if (at(material,"static").as_bool()) continue;
            const auto feature=ngRigString(material,text("feature"),text(""));
            const bool aperture=feature.view()=="sclera";
            if (aperture ? ngRigIsScleraOverlay(material,observation) :
                (feature.view()!="lower" && feature.view()!="upper")) continue;
            for (const auto p : ngRigPoints(ngRigGet(material,text("landmark_cloud"),at(material,"cloud")))) {
                const auto q=anatomicalFrame.local(p);
                const auto side=norm(sub(p,leftEye))<norm(sub(p,rightEye)) ? 0 : 1;
                (aperture ? apertureX : lidX)[side].append(q[0]);
                (aperture ? apertureY : lidY)[side].append(q[1]);
            }
        }
        for (std::size_t i=0;i<2;++i) {
            const auto appendBounds=[&](const auto& xs,const auto& ys) {
                if (xs.empty()) return false;
                const double x0=quantile(xs,.02),x1=quantile(xs,.98);
                const double y0=quantile(ys,.02),y1=quantile(ys,.98);
                if (!(x1>x0 && y1>y0)) return false;
                faceFeatures.eyeBounds.push_back({x0,y0,x1,y1});
                return true;
            };
            if (!appendBounds(apertureX[i],apertureY[i])) appendBounds(lidX[i],lidY[i]);
        }
        if (painted.size()>=3) {
            const auto& bottom=painted.back();
            const auto chinPoint=anatomicalFrame.model({std::midpoint(bottom.bounds[0],bottom.bounds[1]),
                bottom.y,0.});
            if (auto fitted=head_surface::fit(painted,anatomicalFrame,eyeRow,
                sampleFace({chinPoint[0],chinPoint[1]}),faceFeatures)) {
                const contracts::Point3 fallbackPivot{fitted->nape[0],fitted->nape[1],
                    std::midpoint(neckFront,fitted->nape[2])};
                const auto pivot=neckReference.value_or(fallbackPivot);
                if (neckReference) {
                    // The reference origin comes from the standard 3D neck
                    // section, before the torso field supplies its own
                    // limits. Using that field on both sides cancels the
                    // depth correction when the head turns.
                    // The fitted surface is already registered to the artwork
                    // in X and Y. The neck sets the pose pivot independently.
                    headOffset[2]=pivot[2]-templateNeckCenterZ;
                    fitted->translate(headOffset);
                    for (const auto& domain : at(program,"domains").sourceArrayValue()) {
                        if (at(domain,"owner").as_string().view()!="head") continue;
                        auto& surface=aa(registered,at(domain,"id").as_string().view(),402);
                        auto depths=ngRigNumbers(at(surface,"depth_model_units"));
                        for (auto& z : depths) z+=headOffset[2];
                        set(surface,"depth_model_units",numbersJson(depths));
                    }
                }
                fitSideEars(program,registered,materials,*fitted,anatomicalFrame,eyeRow,painted.front().y);
                facialDepthMesh=fitted->mesh;
                facialEyes=fitted->eyes;
                SettingsJsonArray eyePatches;
                SettingsJsonArray eyeBaseDepths;
                for (std::size_t i=0;i<fitted->eyeBaseDepths.size();++i) {
                    facialDepthMesh[i][2]=fitted->eyeBaseDepths[i];
                    eyeBaseDepths.append(fitted->eyeBaseDepths[i]);
                }
                for (const auto& eye : facialEyes) {
                    SettingsJsonArray data;
                    for (const auto pair : {eye.center,eye.horizontal,eye.vertical})
                        for (double v : pair) data.append(v);
                    for (double v : eye.coefficients) data.append(v);
                    eyePatches.append(Json(data));
                }
                const auto savePoints = [&](const std::vector<contracts::Point3>& points) {
                    SettingsJsonArray result;
                    for (const auto p : points) result.append(savePoint(p));
                    return Json(result);
                };
                SettingsJsonArray paintedRim;
                const auto addRim = [&](const head_surface::Row& row, std::size_t side) {
                    const auto p=anatomicalFrame.model({row.bounds[side],row.y,0.});
                    paintedRim.append(array({p[0],p[1]}));
                };
                for (const auto& row : painted) addRim(row,0);
                for (const auto& row : painted | std::views::reverse) addRim(row,1);
                set(program,"head_fitted_surface",object({
                    objectField("skin_part",at(faceMaterial,"uuid")),
                    objectField("painted_rim",Json(paintedRim)),
                    objectField("points",savePoints(fitted->mesh)),
                    objectField("eye_patches",Json(eyePatches)),
                    objectField("eye_base_depths",Json(eyeBaseDepths)),
                    objectField("left_section",savePoints(fitted->earLine[0])),
                    objectField("right_section",savePoints(fitted->earLine[1])),
                    objectField("left_lower_section",savePoints(fitted->lowerEarLine[0])),
                    objectField("right_lower_section",savePoints(fitted->lowerEarLine[1])),
                    objectField("left_ear",savePoint(fitted->ear[0])),
                    objectField("right_ear",savePoint(fitted->ear[1])),
                    objectField("left_jaw",savePoint(fitted->jaw[0])),
                    objectField("right_jaw",savePoint(fitted->jaw[1])),
                    objectField("left_upper",savePoint(fitted->upper[0])),
                    objectField("right_upper",savePoint(fitted->upper[1])),
                    objectField("chin",savePoint(fitted->chin)),
                    objectField("nape",savePoint(fitted->nape))}));
                // Register the scalp to the one rear layer which spans both eyes
                // and the crown. Isolated locks retain their measured hair field.
                Json cap;
                double widest=0.;
                for (const auto& material : at(observation,"materials").sourceArrayValue()) {
                    if (at(material,"static").as_bool() || at(material,"role").as_string().view()!="hair_back") continue;
                    const auto bounds=ngRigNumbers(at(material,"bounds"));
                    if (bounds[0]>std::min(leftEye[0],rightEye[0]) || bounds[2]<std::max(leftEye[0],rightEye[0])
                        || bounds[1]>top || bounds[3]<std::max(leftEye[1],rightEye[1])) continue;
                    if (bounds[2]-bounds[0]>widest) { widest=bounds[2]-bounds[0]; cap=material; }
                }
                if (!cap.is_null()) {
                    const auto contour=observation::ngRigAlphaContour(cap);
                    const auto hairRows=head_surface::outlineRows(ngRigPoints(at(contour,"points")),anatomicalFrame,
                        ngRigNumber(at(contour,"pixel_step")));
                    const auto& scalp=head_template::posteriorScalp;
                    const auto& equator=scalp[scalp.size()-3];
                    const double napeY=anatomicalFrame.local({fitted->nape[0],fitted->nape[1]})[1];
                    // The painted outline fixes the frontal span. Fit height
                    // and sagittal depth independently in the head frame.
                    const head_surface::Row* widestRow=nullptr;
                    for (const auto& row : hairRows) {
                        if (row.y>eyeRow) break;
                        if (!widestRow || row.bounds[1]-row.bounds[0]>widestRow->bounds[1]-widestRow->bounds[0])
                            widestRow=&row;
                    }
                    if (widestRow && napeY>eyeRow) {
                        const double width=widestRow->bounds[1]-widestRow->bounds[0];
                        double skullLeft=inf,skullRight=-inf,skullTop=inf;
                        for (const auto& vertex : fitted->mesh) {
                            const auto q=anatomicalFrame.local({vertex[0],vertex[1]});
                            skullLeft=std::min(skullLeft,q[0]);
                            skullRight=std::max(skullRight,q[0]);
                            skullTop=std::min(skullTop,q[1]);
                        }
                        const double apex=hairRows.front().y;
                        const double skullWidth=std::min(width,skullRight-skullLeft);
                        // Locate the supporting hair surface midway through the
                        // layer. Only clearance present above AND beside the skull
                        // counts as volume; a wide lock does not add depth.
                        const double thickness=std::min(.5*(width-skullWidth),std::max(0.,skullTop-apex));
                        const double scale=(skullWidth+thickness)/(2.*equator.radius);
                        const double earZ=std::midpoint(fitted->ear[0][2],fitted->ear[1][2]);
                        const double referenceEar=std::midpoint(head_template::leftEar[2],head_template::rightEar[2]);
                        const double centerZ=earZ+(equator.centerZ-referenceEar)*scale;
                        // Invert the upper ellipse at each observed section:
                        // y - apex = Ry * (1 - sqrt(1 - (x/Rx)^2)).
                        // The middle arc avoids the quantized tip and the nearly
                        // vertical flanks. Its median rejects stray painted tufts.
                        std::vector<double> upperRadii;
                        for (const auto& row : hairRows) {
                            if (row.y>=widestRow->y) break;
                            const double u=(row.bounds[1]-row.bounds[0])/width;
                            if (u>=.5 && u*u<=.75)
                                upperRadii.push_back((row.y-apex)/(1.-std::sqrt(1.-u*u)));
                        }
                        double radiusY=widestRow->y-apex;
                        if (!upperRadii.empty()) {
                            const auto middle=upperRadii.begin()+upperRadii.size()/2;
                            std::nth_element(upperRadii.begin(),middle,upperRadii.end());
                            radiusY=std::min(*middle,.5*(hairRows.back().y-apex));
                        }
                        const double earRow=anatomicalFrame.local({std::midpoint(fitted->ear[0][0],fitted->ear[1][0]),
                            std::midpoint(fitted->ear[0][1],fitted->ear[1][1])})[1];
                        if (apex+radiusY>=earRow) radiusY=widestRow->y-apex;
                        const double centerY=apex+radiusY;
                        SettingsJsonArray outline;
                        for (const auto& row : hairRows) {
                            if (row.y>napeY) break;
                            outline.append(array({row.y,row.bounds[0],row.bounds[1]}));
                        }
                        // The skull and hair share an ear plane and nape.
                        const auto& earSection=scalp[scalp.size()-2];
                        SettingsJsonArray sections;
                        if (earRow>centerY && napeY>earRow) for (const auto& section : scalp) {
                            double y;
                            if (section.y<=equator.y) y=std::lerp(hairRows.front().y,centerY,
                                (section.y-scalp.front().y)/(equator.y-scalp.front().y));
                            else if (section.y<=earSection.y) y=std::lerp(centerY,earRow,
                                (section.y-equator.y)/(earSection.y-equator.y));
                            else y=std::lerp(earRow,napeY,(section.y-earSection.y)/(scalp.back().y-earSection.y));
                            sections.append(array({y,(section.centerZ-equator.centerZ)*scale,
                                section.rearRelief/equator.rearRelief}));
                        }
                        if (width>0. && radiusY>0.) set(program,"rear_hair_surface",object({
                            objectField("axial_profile",Json(sections)),
                            objectField("outline_rows",Json(outline)),
                            objectField("part",at(cap,"uuid")),objectField("side",array({anatomicalFrame.tangent[0],anatomicalFrame.tangent[1]})),
                            objectField("center",array({std::midpoint(widestRow->bounds[0],widestRow->bounds[1]),centerY,centerZ})),
                            objectField("radii",array({width*.5,radiusY,(equator.centerZ-equator.sideZ+equator.rearRelief)*scale})),
                            objectField("eye_y",eyeRow),objectField("nape_y",napeY)}));
                    }
                }
                const bool hasHair=std::ranges::any_of(byRole,[](const auto& member) {
                    const auto role=member.first.view();
                    return role=="hair_front" || role.starts_with("hair_side/");
                });
                if (hasHair) hairShell=hair_surface::fit(fitted->mesh,anatomicalFrame,w);
                if (hairShell) {
                    std::array<double,4> hairBounds{inf,inf,-inf,-inf};
                    for (const auto& domain : at(program,"domains").sourceArrayValue()) {
                        const auto& surface=aa(registered,at(domain,"id").as_string().view(),401);
                        const auto role=at(surface,"reference_component").as_string().view();
                        if (role!="hair_front" && !role.starts_with("hair_side/")) continue;
                        const auto b=ngRigNumbers(at(surface,"bounds"));
                        hairBounds[0]=std::min(hairBounds[0],b[0]);
                        hairBounds[1]=std::min(hairBounds[1],b[1]);
                        hairBounds[2]=std::max(hairBounds[2],b[2]);
                        hairBounds[3]=std::max(hairBounds[3],b[3]);
                    }
                    double maxYaw=0.;
                    for (const auto& driver : drivers) {
                        if (at(driver,"parameter").as_string().view()!="Face::Yaw-Pitch" ||
                            at(driver,"bone").as_string().view()!="Head" ||
                            at(driver,"binding").as_string().view()!="transform.r.y") continue;
                        for (const auto& key : at(driver,"values").sourceArrayValue())
                            maxYaw=std::max(maxYaw,std::abs(ngRigNumber(at(key,"value"))));
                    }
                    compat::Slice<double> rearX,rearY,rearZ,rearFrame;
                    double crownJoin=inf;
                    const double faceTop=painted.front().y;
                    if (const auto rear=byRole.find("hair_back"); rear!=byRole.end()) {
                        const auto& surface=*rear->second;
                        rearX=ngRigNumbers(at(surface,"xs"));
                        rearY=ngRigNumbers(at(surface,"ys"));
                        rearZ=ngRigNumbers(at(surface,"depth_model_units"));
                        rearFrame=ngRigNumbers(at(surface,"parent_to_root"));
                        if (!cap.is_null()) {
                            for (const auto& material : at(observation,"materials").sourceArrayValue()) {
                                const auto role=at(material,"role").as_string().view();
                                if (at(material,"static").as_bool() || (role!="hair_front" && role!="hair_side")) continue;
                                compat::Slice<Point2> roots;
                                for (const auto p : ngRigPoints(at(material,"cloud")))
                                    if (anatomicalFrame.local(p)[1]<faceTop) roots.append(p);
                                if (roots.empty()) continue;
                                compat::Slice<bool> overlap;
                                observation::ngRigAlphaCoverage(cap,roots,text("alpha_runs_32"),&overlap);
                                for (std::size_t i=0;i<roots.size();++i)
                                    if (overlap[i]) crownJoin=std::min(crownJoin,anatomicalFrame.local(roots[i])[1]);
                            }
                        }
                    }
                    std::optional<double> scalpCenterZ;
                    if (const auto volume=program.sourceObjectRef().if_contains("rear_hair_surface")) {
                        scalpCenterZ=ngRigNumbers(at(*volume,"center"))[2];
                        const auto& profile=at(*volume,"axial_profile").sourceArrayValue();
                        if (!profile.empty()) *scalpCenterZ+=ngRigNumbers(profile[0])[1];
                    }
                    const auto joinCrown=[&](Point2 p,double depth,double floor) {
                        const double y=anatomicalFrame.local(p)[1];
                        if (!std::isfinite(crownJoin) || y>=faceTop || faceTop-crownJoin<.02*w)
                            return std::pair{depth,floor};
                        const double weight=1.-head_surface::ease((y-crownJoin)/(faceTop-crownJoin));
                        const double rx=p[0]-rearFrame[2], ry=p[1]-rearFrame[5];
                        const double det=rearFrame[0]*rearFrame[4]-rearFrame[1]*rearFrame[3];
                        if (std::abs(det)<=1e-9) return std::pair{depth,floor};
                        const double rear=scalpCenterZ ? *scalpCenterZ :
                            sample(rearX,rearY,rearZ,{(rearFrame[4]*rx-rearFrame[1]*ry)/det,
                                (rearFrame[0]*ry-rearFrame[3]*rx)/det});
                        const double attached=std::lerp(depth,rear,weight);
                        const double minimum=std::isfinite(floor)?std::lerp(floor,std::min(floor,rear),weight):floor;
                        return std::pair{attached,minimum};
                    };
                    if (maxYaw>1e-6 && hairBounds[2]>hairBounds[0] && hairBounds[3]>hairBounds[1]) {
                        set(program,"fringe_temple_coverage",fringeTempleCoverage(observation,faceMaterial,painted,anatomicalFrame,eyeRow,w));
                        hair_surface::limitProjection(*hairShell,fitted->mesh,hairBounds,w,
                            .62/std::tan(maxYaw),.40,joinCrown);
                        if (std::isfinite(crownJoin)) set(program,"front_hair_crown_join",array({crownJoin,faceTop}));
                    }
                }
                if (!neckMaterial.is_null()) {
                    auto updated = at(scaffold,"bones").sourceArrayValue().duplicate();
                    for (auto& bone : updated) {
                        if (at(bone,"id").as_string().view()!="Head") continue;
                        const auto head=ngRigNumbers(at(bone,"head"));
                        const auto tail=ngRigNumbers(at(bone,"tail"));
                        set(bone,"head",array({pivot[0],pivot[1],head[2]}));
                        set(bone,"tail",array({pivot[0]+tail[0]-head[0],pivot[1]+tail[1]-head[1],tail[2]}));
                        set(bone,"pose_origin_z",pivot[2]);
                    }
                    set(scaffold,"bones",updated);
                    set(program,"head_neck_pivot",savePoint(pivot));
                }
            }
        }
        const auto placed=[&](contracts::Point3 p) {
            for (std::size_t i=0; i<3; ++i) p[i]+=headOffset[i];
            return savePoint(p);
        };
        set(program,"head_anatomical_fit",array({fit.centerX+headOffset[0],fit.faceTop+headOffset[1],
            fit.width,fit.height,fit.depthOrigin+headOffset[2],fit.depthScale}));
        set(program,"head_anatomical_landmarks",object({
            objectField("left_ear",placed(leftEar)),objectField("right_ear",placed(rightEar)),
            objectField("left_jaw",placed(leftJaw)),objectField("right_jaw",placed(rightJaw)),
            objectField("crown",placed(crown)),
            objectField("neck_front",neckReference ? (*neckReference)[2]+neckHalfDepth : neckFront),
            objectField("neck_back",neckReference ? (*neckReference)[2]-neckHalfDepth : neckBackDepth)}));
        for (const auto& domain : at(program,"domains").sourceArrayValue()) {
            if (at(domain,"chart").as_string().view()!="neck") continue;
            auto& surface=aa(registered,at(domain,"id").as_string().view(),401);
            const auto points=ngRigPoints(at(surface,"points"));
            compat::Slice<double> depths;
            for (const auto p : points) {
                const double v=(p[1]-fit.faceTop)/fit.height;
                const auto next=std::ranges::upper_bound(sections,v,{},[](const auto& section) {return section[0];});
                const auto i=std::clamp<std::ptrdiff_t>(next-sections.begin(),1,sections.size()-1);
                const auto& a=sections[i-1];
                const auto& b=sections[i];
                const double t=std::clamp((v-a[0])/(b[0]-a[0]),0.,1.);
                const double radius=neckWidth*std::lerp(a[1],b[1],t)/sections.front()[1];
                const double u=std::clamp((p[0]-neckCenter)/radius,-1.,1.);
                const double front=neckFront+w*(std::lerp(a[2],b[2],t)-sections.front()[2]);
                const double back=neckBackDepth+w*(std::lerp(a[3],b[3],t)-sections.front()[3]);
                depths.append(std::midpoint(front,back)+(front-back)*.5*std::sqrt(1.-u*u));
            }
            set(surface,"depth_model_units",numbersJson(depths));
        }
    }
    for (const auto& carrier : at(program,"carriers").sourceArrayValue()) {
        const auto domain=at(carrier,"domain_id").as_string();
        auto& surface=aa(registered,domain.view(),401);
        const auto role=at(surface,"reference_component").as_string().view();
        if (!role.starts_with("hair_side/")) continue;
        auto material=aa(materials,ngRigUnsigned(at(carrier,"part")),401);
        if (material.sourceObjectRef().if_contains("receiver")) continue;
        sideLayers[std::string(role)].push_back({&surface,
            ngRigNumbers(ngRigGet(material,literalKey("draw_order_zsort_path"),Json(SettingsJsonArray{}))),
            ngRigUnsigned(at(material,"source_order"))});
    }
    if (hairShell) {
        set(program,"front_hair_shell",hair_surface::encode(*hairShell));
        const auto paintSideHair=[&](Json& surface, double separation, int sideOfFace) {
            hair_surface::SideLayer layer{faceWidth,separation,{}};
            if (sideOfFace<0) {
                const auto landmarks=at(program,"head_anatomical_landmarks");
                const auto left=ngRigNumbers(at(landmarks,"left_ear"));
                const auto right=ngRigNumbers(at(landmarks,"right_ear"));
                const auto leftLocal=hairShell->frame.local({left[0],left[1]});
                const auto rightLocal=hairShell->frame.local({right[0],right[1]});
                const auto bounds=ngRigNumbers(at(surface,"bounds"));
                const auto center=hairShell->frame.local({std::midpoint(bounds[0],bounds[2]),
                    std::midpoint(bounds[1],bounds[3])});
                const bool onLeft=center[0]<std::midpoint(leftLocal[0],rightLocal[0]);
                layer.rear=contracts::Point3{onLeft ? leftLocal[1] : rightLocal[1],onLeft ? left[2] : right[2],
                    ngRigNumber(at(landmarks,"neck_back"))};
            }
            compat::Slice<double> depths;
            for (const auto p : ngRigPoints(at(surface,"points"))) depths.append(layer.depth(*hairShell,p));
            set(surface,"depth_model_units",numbersJson(depths));
            set(surface,"hair_side_shell",layer.encode());
            set(surface,"hair_depth_side_of_face",sideOfFace);
        };
        const auto compareDrawOrder=[](const auto& a, const auto& b) {
            for (std::size_t i=0; i<std::min(a.size(),b.size()); ++i) {
                if (a[i]>b[i]) return -1; // Larger zSort is drawn farther back.
                if (a[i]<b[i]) return 1;
            }
            return 0;
        };
        const auto faceOrder=ngRigNumbers(ngRigGet(faceMaterial,literalKey("draw_order_zsort_path"),
            Json(SettingsJsonArray{})));
        std::set<Json*> paintedSideHair;
        for (auto& [side,layers] : sideLayers) {
            std::stable_sort(layers.begin(),layers.end(),[&](const auto& a,const auto& b) {
                if (a.drawOrder.empty()!=b.drawOrder.empty()) return !a.drawOrder.empty();
                const int order=compareDrawOrder(a.drawOrder,b.drawOrder);
                if (order) return order<0;
                if (a.drawOrder.size()!=b.drawOrder.size()) return a.drawOrder.size()<b.drawOrder.size();
                return a.sourceOrder<b.sourceOrder;
            });
            std::erase_if(layers,[&](const auto& layer) {
                return !paintedSideHair.insert(layer.surface).second;
            });
            for (std::size_t rank=0; rank<layers.size(); ++rank) {
                const auto& layer=layers[rank];
                const double separation=(.004+.012*(layers.size()-rank-1.)/layers.size())*faceWidth;
                paintSideHair(*layer.surface,separation,compareDrawOrder(layer.drawOrder,faceOrder));
            }
        }
        for (const auto& domain : at(program,"domains").sourceArrayValue()) {
            auto& surface=aa(registered,at(domain,"id").as_string().view(),401);
            const auto role=at(surface,"reference_component").as_string().view();
            if (role.starts_with("hair_side/") && !paintedSideHair.contains(&surface))
                paintSideHair(surface,.004*faceWidth,0);
            if (role!="hair_front") continue;
            const double offset=.012*faceWidth;
            compat::Slice<double> depths;
            for (const auto p : ngRigPoints(at(surface,"points"))) depths.append(hairShell->depth(p,true)+offset);
            set(surface,"depth_model_units",numbersJson(depths));
            set(surface,"hair_shell_offset",offset);
        }
    }
    if (hairShell) {
        fitCrownBands(program,registered,materials,*hairShell,faceWidth);
        fitCrownEars(program,registered,materials,*hairShell);
    }
    // Hair layers already have their own fitted surface and placement.
    // Apply facial relief after that placement so padded face samples cannot
    // shift an entire side-hair layer.
    if (!facialDepthMesh.empty()) for (const auto& domain : at(program,"domains").sourceArrayValue()) {
        auto& surface=aa(registered,at(domain,"id").as_string().view(),401);
        if (at(surface,"reference_component").as_string().view()!="face") continue;
        compat::Slice<double> depths;
        for (const auto p : ngRigPoints(at(surface,"points")))
            depths.append(head_surface::frontDepthAt(facialDepthMesh,p,facialEyes));
        set(surface,"depth_model_units",numbersJson(depths));
    }
    const auto scale=dmax(1.,dmax(extent[2]-extent[0],extent[3]-extent[1])*.42/2.9);
    for(auto& carrier:at(program,"carriers").sourceArrayValue()) {
        auto old=carrier; carrier=duplicateObject(aa(registered,at(carrier,"domain_id").as_string().view(),401));
        for(auto key:{literalKey("part"),literalKey("path"),literalKey("role"),literalKey("unit"),literalKey("side")})
            set(carrier,key,at(old,key.view()));
        auto depths=ngRigNumbers(at(carrier,"depth_model_units")); for(auto& z:depths) z=std::rint(z/scale*1e6)/1e6;
        set(carrier,"depth",numbersJson(depths));
    }
    set(program,"native_depth_scale",scale);
    if (faceBounds[2]>faceBounds[0] && faceBounds[3]>faceBounds[1])
        set(program,"head_surface_fit",array({faceBounds[0],faceBounds[1],faceBounds[2],faceBounds[3],
        ngRigNumber(at(at(common,"bone_z"),"Head"))*torso}));
    set(program,"reference_template",object({objectField("sha256",at(common,"content_sha256")),objectField("count",1),
        objectField("reference_count",at(common,"reference_count")),objectField("torso_length",torso),
        objectField("motion_policy",at(common,"motion_policy"))}));
    return program;
}
}

