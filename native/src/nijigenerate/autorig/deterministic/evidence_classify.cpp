#include "detail/evidence.hpp"
#include "observation.hpp"
#include <algorithm>
#include <numeric>
#include <set>
namespace nijigenerate::autorig::deterministic::evidence {
using namespace detail;
namespace {
bool inFront(const Json& a,const Json& b) {
    const auto x=ngRigNumbers(getEvidence(a,"draw_order_zsort_path",JsonArray{}));
    const auto y=ngRigNumbers(getEvidence(b,"draw_order_zsort_path",JsonArray{}));
    const auto n=std::min(x.size(),y.size());
    if (!n) return false;
    const auto diff=std::mismatch(x.begin(),x.begin()+n,y.begin());
    return diff.first!=x.begin()+n && *diff.first<*diff.second;
}

// Resolve long opposing leg surfaces before proximity can attach them to
// the clothing that meets their upper edge.
void classifyLegGeometry(JsonArray& materials, Json overrides, const std::array<double,4>& face) {
    const double width=face[2]-face[0], height=face[3]-face[1];
    if (width<=0. || height<=0.) return;
    const double center=std::midpoint(face[0],face[2]);
    struct Leg {
        std::size_t index;
        double top,bottom,span,solid;
    };
    std::array<bool,2> hasLeg{};
    std::array<std::vector<Leg>,2> candidates;
    for (std::size_t i=0;i<materials.size();++i) {
        auto material=materials[i];
        if (atEvidence(material,"static").as_bool()) continue;
        const auto cloud=ngRigPoints(atEvidence(material,"cloud"));
        if (cloud.empty()) continue;
        std::size_t rightCount=0;
        double minX=INFINITY,minY=INFINITY,maxX=-INFINITY,maxY=-INFINITY;
        for (const auto p : cloud) {
            rightCount+=p[0]<center;
            minX=std::min(minX,p[0]); maxX=std::max(maxX,p[0]);
            minY=std::min(minY,p[1]); maxY=std::max(maxY,p[1]);
        }
        const double rightFraction=double(rightCount)/cloud.size();
        const auto role=atEvidence(material,"role").as_string().view();
        if (role=="leg") {
            hasLeg[0]|=rightFraction>.15;
            hasLeg[1]|=rightFraction<.85;
        }
        const auto* manual=material.sourceObjectRef().if_contains("receiver");
        auto* override=evidenceObject(overrides).if_contains(atEvidence(material,"path").as_string().view());
        if ((role!="" && role!="leg") || manual ||
            (override && evidenceObject(*override).if_contains("role"))) continue;
        const double top=(minY-face[1])/height, bottom=(maxY-face[1])/height;
        const double span=(maxX-minX)/width;
        if (top<1.25 || top>3.65 || bottom-top<1.35 || span<.20 || span>1.05 ||
            (rightFraction>.16 && rightFraction<.84)) continue;
        const auto dimensions=ngRigNumbers(getEvidence(material,"texture_size",JsonArray{}));
        if (dimensions.size()!=2 || dimensions[0]<=0. || dimensions[1]<=0.) continue;
        const auto runs=getEvidence(material,"alpha_runs_128",JsonArray{}).sourceArrayValue();
        double area=0.;
        for (std::size_t j=1;j<runs.size();j+=2) area+=ngRigNumber(runs[j]);
        const double solid=area/(dimensions[0]*dimensions[1]);
        if (solid<.17) continue;
        candidates[rightFraction>.5 ? 0 : 1].push_back({i,top,bottom,span,solid});
    }
    if (hasLeg[0] && hasLeg[1]) return;
    const Leg* selectedRight=nullptr;
    const Leg* selectedLeft=nullptr;
    double best=-INFINITY;
    for (const auto& right : candidates[0]) for (const auto& left : candidates[1]) {
        if (std::abs(right.top-left.top)>.48 || std::abs(right.bottom-left.bottom)>.55 ||
            std::abs(right.span-left.span)>.42) continue;
        const double score=(right.bottom-right.top)+(left.bottom-left.top)+right.solid+left.solid-
            2.*std::abs(right.top-left.top)-std::abs(right.bottom-left.bottom);
        if (score>best) { best=score; selectedRight=&right; selectedLeft=&left; }
    }
    if (!selectedRight) return;
    const std::array selected{selectedRight,selectedLeft};
    for (std::size_t side=0;side<hasLeg.size();++side) {
        if (hasLeg[side]) continue;
        auto& leg=materials[selected[side]->index];
        setEvidence(leg,"role",literalEvidence("leg"));
        setEvidence(leg,"semantic_source",literalEvidence("bilateral_leg_alpha_support"));
    }
}

// A mask on a belt can have its own ears, mouth and hanging trim. Resolve
// the connected family before each detail picks an unrelated nearest panel.
void classifyWaistOrnaments(JsonArray& materials,Json overrides,const std::array<double,4>& face,
        const auto& bounds) {
    struct Detail { std::size_t index; std::string label; std::array<double,4> box; };
    std::vector<Detail> details;
    std::vector<std::size_t> belts;
    for (std::size_t i=0;i<materials.size();++i) {
        const auto& m=materials[i];
        if (atEvidence(m,"static").as_bool() || m.sourceObjectRef().if_contains("receiver")) continue;
        const auto role=atEvidence(m,"role").as_string().view();
        if (role=="waistwear") belts.push_back(i);
        if ((!role.empty() && role!="ear") || !atEvidence(m,"feature").as_string().empty()) continue;
        const auto* assignment=evidenceObject(overrides).if_contains(atEvidence(m,"path").as_string().view());
        if (assignment && (assignment->sourceObjectRef().if_contains("role") ||
                           assignment->sourceObjectRef().if_contains("feature"))) continue;
        const auto cloud=ngRigPoints(atEvidence(m,"cloud"));
        if (cloud.empty()) continue;
        const auto b=bounds(cloud);
        if (b[1]<=face[3] || b[2]-b[0]>=face[2]-face[0] || b[3]-b[1]>=face[3]-face[1]) continue;
        details.push_back({i,nameTokens(atEvidence(m,"name").as_string()),b});
    }
    for (const auto& root : details) {
        const auto last=root.label.rfind('_');
        if (!last || last==std::string::npos || (!root.label.ends_with("_face") &&
                !root.label.ends_with("_mask"))) continue;
        const auto prefix=root.label.substr(0,last+1);
        const auto samples=ngRigPoints(atEvidence(materials[root.index],"cloud"));
        double coverage=0.;
        std::size_t host=materials.size();
        for (auto i : belts) {
            const auto area=observation::ngRigAlphaCoverage(materials[i],samples,
                compat::RetainedString::fromStaticLiteral("alpha_runs_32"));
            if (area>coverage) { coverage=area; host=i; }
        }
        if (host==materials.size()) continue;
        std::vector<const Detail*> group{&root};
        bool hasFeatures=false;
        for (std::size_t j=0;j<group.size();++j) for (const auto& d : details) {
            if (!d.label.starts_with(prefix) || std::ranges::find(group,&d)!=group.end()) continue;
            const auto& b=group[j]->box;
            if (d.box[0]>b[2] || d.box[2]<b[0] || d.box[1]>b[3] || d.box[3]<b[1]) continue;
            static const std::regex feature("(^|_)(ears?|eyes?|mouth|nose)(_|$)");
            hasFeatures|=std::regex_search(d.label.substr(prefix.size()),feature);
            group.push_back(&d);
        }
        if (!hasFeatures) continue;
        for (const auto* member : group) {
            auto& m=materials[member->index];
            setEvidence(m,"role",literalEvidence("pelvis_accessory"));
            setEvidence(m,"semantic_source",literalEvidence("waist_ornament_family"));
            setEvidence(m,"support_part",atEvidence(materials[host],"uuid"));
        }
    }
}

void classifyFacialGeometry(JsonArray& materials, Json overrides, const std::array<double,4>& face) {
    struct Surface {
        std::size_t index;
        std::uint64_t id, receiver;
        double x, y, width, height, pale;
        std::size_t clippedParts = 0;
    };
    const double width = face[2]-face[0], height = face[3]-face[1];
    if (width <= 0. || height <= 0.) return;
    std::vector<Surface> surfaces;
    for (std::size_t i = 0; i < materials.size(); ++i) {
        auto material = materials[i];
        if (atEvidence(material,"static").as_bool() ||
            !evidenceObject(material).if_contains("pale_alpha_fraction")) continue;
        auto* override = evidenceObject(overrides).if_contains(atEvidence(material,"path").as_string().view());
        if (override && (evidenceObject(*override).if_contains("role") ||
                         evidenceObject(*override).if_contains("feature"))) continue;
        auto cloud = ngRigPoints(atEvidence(material,"cloud"));
        if (cloud.empty()) continue;
        auto left = cloud[0][0], right = left, top = cloud[0][1], bottom = top;
        for (const auto& point : cloud) {
            left = std::min(left,point[0]); right = std::max(right,point[0]);
            top = std::min(top,point[1]); bottom = std::max(bottom,point[1]);
        }
        const auto x = ((left+right)*.5-face[0])/width, y = ((top+bottom)*.5-face[1])/height;
        const auto w = (right-left)/width, h = (bottom-top)/height;
        if (x < .06 || x > .94 || y < .24 || y > .98 || w < .004 || w > .46 || h < .004 || h > .30) continue;
        surfaces.push_back({i,ngRigUnsigned(atEvidence(material,"uuid")),
            ngRigUnsigned(getEvidence(material,"receiver",0)),x,y,w,h,
            ngRigNumber(atEvidence(material,"pale_alpha_fraction"))});
    }
    for (auto& parent : surfaces)
        for (const auto& child : surfaces)
            parent.clippedParts += child.receiver == parent.id;
    auto assign = [&](const Surface& surface, auto feature, auto reason) {
        auto& material = materials[surface.index];
        setEvidence(material,"role",literalEvidence("face_feature"));
        setEvidence(material,"feature",feature);
        setEvidence(material,"semantic_source",reason);
    };
    const Surface* rightEye = nullptr;
    const Surface* leftEye = nullptr;
    double bestPair = -std::numeric_limits<double>::infinity();
    const auto aperture = [](const Surface& eye) {
        return eye.width >= .10 && eye.height >= .035 && eye.height <= .24 && eye.y <= .75 &&
            (eye.pale >= .60 || eye.clippedParts > 0);
    };
    for (const auto& right : surfaces) {
        if (!aperture(right) || right.x >= .44) continue;
        for (const auto& left : surfaces) {
            if (!aperture(left) || left.x <= .56 || std::abs(left.y-right.y) > .07 ||
                std::abs(left.width-right.width) > .10 || std::abs(left.height-right.height) > .08) continue;
            const double score = left.pale+right.pale+.23*(bool(left.clippedParts)+bool(right.clippedParts)) -
                3.*std::abs(left.y-right.y)-2.*std::abs(left.width-right.width)-
                2.*std::abs(left.x+right.x-1.)-.7*std::abs((left.x-right.x)-.49);
            if (score > bestPair) { bestPair = score; rightEye = &right; leftEye = &left; }
        }
    }
    if (!rightEye) return;
    assign(*rightEye,literalEvidence("sclera"),literalEvidence("bilateral_eye_aperture"));
    assign(*leftEye,literalEvidence("sclera"),literalEvidence("bilateral_eye_aperture"));
    for (const auto* eye : {rightEye,leftEye}) {
        for (const auto& candidate : surfaces) {
            if (candidate.id == eye->id) continue;
            const double dx = std::abs(candidate.x-eye->x), dy = candidate.y-eye->y;
            if (candidate.receiver == eye->id ||
                (dx < .22*eye->width && std::abs(dy) < .4*eye->height &&
                 candidate.width > .22*eye->width && candidate.width < .85*eye->width &&
                 candidate.height > .42*eye->height && candidate.pale < .35 && candidate.width/candidate.height < 1.8))
                assign(candidate,literalEvidence("iris"),literalEvidence("eye_aperture_contents"));
        }
    }
    const double center = (rightEye->x+leftEye->x)*.5, eyeRow = (rightEye->y+leftEye->y)*.5;
    const Surface* mouth = nullptr;
    double bestMouth = -std::numeric_limits<double>::infinity();
    for (const auto& candidate : surfaces) {
        // A lip, tooth or tongue can be wider than its aperture.
        const auto feature=atEvidence(materials[candidate.index],"feature").as_string().view();
        if (candidate.receiver || (!feature.empty() && feature!="mouth")) continue;
        if (std::abs(candidate.x-center) > .10 || candidate.y < std::max(.65,eyeRow+.13) ||
            candidate.y > .96 || candidate.width < .055 || candidate.width > .40 ||
            candidate.height > .18 || (feature.empty() && candidate.width < 1.3*candidate.height)) continue;
        const double score = .8*bool(candidate.clippedParts) + .5*(feature=="mouth") + candidate.width -
            4.*std::abs(candidate.x-center) - std::abs(candidate.y-.84) - .25*candidate.pale;
        if (score > bestMouth) { bestMouth = score; mouth = &candidate; }
    }
    if (!mouth) return;
    assign(*mouth,literalEvidence("mouth"),literalEvidence("central_lower_face_aperture"));
    // Resolve an undirected lip only when a matching stroke bounds the
    // opposite side. A single outline spanning the opening stays intact.
    const auto atOpening = [&](const Surface& s) {
        return s.id!=mouth->id && !s.receiver &&
            std::abs(s.x-mouth->x)<mouth->width*.25 &&
            std::abs(s.y-mouth->y)<mouth->height &&
            s.width>=mouth->width*.5 && s.width<=mouth->width*1.5;
    };
    bool upper=false,lower=false;
    for (const auto& s : surfaces) if (atOpening(s)) {
        auto feature=atEvidence(materials[s.index],"feature").as_string().view();
        upper|=feature=="mouth_upper_lip";
        lower|=feature=="mouth_lower_lip";
    }
    for (const auto& s : surfaces) if (atOpening(s)) {
        const auto feature=atEvidence(materials[s.index],"feature").as_string().view();
        if (feature=="mouth" && mouth->clippedParts && !s.clippedParts) {
            assign(s,literalEvidence("mouth_outline"),literalEvidence("rim_over_clipping_aperture"));
            continue;
        }
        if (feature!="mouth_outline" || upper==lower || s.height>=mouth->height) continue;
        if (upper && s.y>mouth->y)
            assign(s,literalEvidence("mouth_lower_lip"),literalEvidence("opposed_lip_contours"));
        if (lower && s.y<mouth->y)
            assign(s,literalEvidence("mouth_upper_lip"),literalEvidence("opposed_lip_contours"));
    }
    for (const auto& candidate : surfaces) {
        if (candidate.receiver != mouth->id) continue;
        const auto oldFeature = atEvidence(materials[candidate.index],"feature").as_string().view();
        if (oldFeature.starts_with("mouth_")) continue;
        assign(candidate,candidate.pale > .65 ?
            (candidate.y < mouth->y ? literalEvidence("mouth_upper_teeth") : literalEvidence("mouth_lower_teeth")) :
            literalEvidence("mouth_tongue"), literalEvidence("mouth_aperture_contents"));
    }
    const Surface* nose = nullptr;
    double bestNose = -std::numeric_limits<double>::infinity();
    for (const auto& candidate : surfaces) {
        if (atEvidence(materials[candidate.index],"feature").as_string().view().starts_with("mouth")) continue;
        if (std::abs(candidate.x-center) > .10 || candidate.y < eyeRow+.06 ||
            candidate.y > mouth->y-.055 || candidate.width > .19 || candidate.height > .13 ||
            candidate.receiver || candidate.clippedParts) continue;
        const double score = -4.*std::abs(candidate.x-center) -
            1.5*std::abs(candidate.y-std::lerp(eyeRow,mouth->y,.60));
        if (score > bestNose) { bestNose = score; nose = &candidate; }
    }
    if (nose) assign(*nose,literalEvidence("nose"),literalEvidence("central_feature_between_eyes_and_mouth"));
}
}
void ngRigPropagateClippingVisibility(JsonArray& materials) {
    UnsignedEvidenceMap<std::uint64_t,std::size_t> indices;
    {
        const auto indexed=materials;
        for(std::size_t i=0;i<indexed.size();++i) {
            auto material=indexed[i];
            indices[ngRigUnsigned(atEvidence(material,"uuid"))]=i;
        }
    }
    bool changed;
    do {changed=false;for(auto active=materials;auto& m:active)if(atEvidence(m,"active").as_bool())if(auto r=evidenceObject(m).if_contains("receiver")) {
        auto i=indices.find(ngRigUnsigned(*r));if(i!=indices.end()&&!atEvidence(materials[i->second],"active").as_bool()){setEvidence(m,"active",false);changed=true;}
    }}while(changed);
}
void ngRigResolveGroupReceivers(JsonArray& materials,JsonArray groups,bool classified) {
    UnsignedEvidenceMap<std::uint64_t,bool> materialIds,groupIds;
    for(const auto initial=materials;auto m:initial)materialIds[ngRigUnsigned(atEvidence(m,"uuid"))]=true;
    for(auto g:groups)groupIds[ngRigUnsigned(atEvidence(g,"uuid"))]=true;
    for(auto current=materials;auto& m:current) {
        auto receiver=evidenceObject(m).if_contains("receiver");if(!receiver)continue;
        auto original=getEvidence(m,"mask_receiver",*receiver);auto id=ngRigUnsigned(original);
        if(materialIds.contains(id)||!groupIds.contains(id))continue;
        Json selected;double order=std::numeric_limits<double>::infinity();
        for(const auto candidates=materials;auto c:candidates) {
            if(!atEvidence(c,"active").as_bool())continue;if(classified&&getEvidence(c,"static",false).as_bool())continue;
            auto ancestors=evidenceObject(c).if_contains("ancestor_ids");if(!ancestors)continue;bool belongs=false;
            for(auto a:ancestors->sourceArrayValue())if(ngRigUnsigned(a)==id)belongs=true;
            auto candidateOrder=ngRigNumber(atEvidence(c,"source_order"));if(belongs&&candidateOrder<order){selected=atEvidence(c,"uuid");order=candidateOrder;}
        }
        setEvidence(m,"mask_receiver",original);
        if(order==std::numeric_limits<double>::infinity()){if(classified)setEvidence(m,"static",true);else setEvidence(m,"active",false);}
        else setEvidence(m,"receiver",selected);
    }
}
void ngRigPropagateClippingStatic(JsonArray& materials,JsonArray groups) {
    UnsignedEvidenceMap<std::uint64_t,std::size_t> indices;
    {
        const auto indexed=materials;
        for(std::size_t i=0;i<indexed.size();++i) {
            auto material=indexed[i];
            indices[ngRigUnsigned(atEvidence(material,"uuid"))]=i;
        }
    }
    bool changed;
    do {
        compat::Slice<bool> previous;for(const auto initial=materials;auto m:initial)previous.append(getEvidence(m,"static",false).as_bool());
        for(auto current=materials;auto& m:current) {auto r=evidenceObject(m).if_contains("receiver");if(!r)continue;auto original=getEvidence(m,"mask_receiver",*r);
            auto index=indices.find(ngRigUnsigned(original));if(index!=indices.end()&&getEvidence(materials[index->second],"static",false).as_bool())setEvidence(m,"static",true);}
        ngRigResolveGroupReceivers(materials,groups,true);changed=false;
        {
            const auto current=materials;
            for(std::size_t i=0;i<current.size();++i) {
                auto material=current[i];
                if(previous[i]!=getEvidence(material,"static",false).as_bool())changed=true;
            }
        }
    }while(changed);
}
Json ngRigClassifyMaterials(Json observation,Json options,std::shared_ptr<framework::AutoRigTaskContext> context) {
    std::string phase = "material classification inputs";
    try {
    auto specification=templates::ngRigMaterialRoles(),overrides=getEvidence(options,"materials",SettingsJsonObject{});
    JsonArray materials;compat::Slice<bool> explicitRole;
    for(const auto originals=atEvidence(observation,"materials").sourceArrayValue();auto original:originals) {
        ngRigCheckpoint(context);auto record=duplicateEvidence(original);Strings ancestors;
        phase = "material ancestry: " + std::string(atEvidence(original,"path").as_string().view());
        if(auto p=evidenceObject(original).if_contains("ancestors"))for(auto parent:p->sourceArrayValue())ancestors.append(parent.as_string());
        else {
            auto path = atEvidence(original,"path").as_string();
            std::size_t start = 0;
            for (;;) {
                const auto end = path.view().find('/', start);
                if (end == std::string_view::npos) break;
                ancestors.append(path.slice(start, end));
                start = end + 1;
            }
        }
        auto role=semanticRole(atEvidence(original,"name").as_string(),ancestors);
        auto feature=ngRigMaterialFeature(atEvidence(original,"name").as_string(),ancestors);
        if(role.view()=="pelvis_accessory")feature=compat::RetainedString::fromStaticLiteral("");
        auto overrideRecord=evidenceObject(overrides).if_contains(atEvidence(original,"path").as_string().view());
        if(overrideRecord) {
            feature=ngRigString(*overrideRecord,stringLiteralEvidence("feature"),feature);
            const std::array<std::string_view,16> valid{"","mouth","mouth_tongue","mouth_upper_teeth","mouth_lower_teeth","mouth_outline","mouth_upper_lip","mouth_lower_lip","brow","sclera","iris","corner","upper","lower","fold","nose"};
            enforceEvidenceLazy(std::find(valid.begin(),valid.end(),feature.view())!=valid.end(),[&]{return "Unknown material feature override: "+std::string(feature.view());},294);
            if(auto side=evidenceObject(*overrideRecord).if_contains("side")){auto s=(*side).as_string().view();enforceEvidence(s.empty()||s=="L"||s=="R","Unknown model side override",299);setEvidence(record,"side_override",*side);}
        }
        bool overridden=overrideRecord&&evidenceObject(*overrideRecord).if_contains("role");
        if(overridden){role=atEvidence(*overrideRecord,"role").as_string();bool valid=false;for(auto rule:atEvidence(specification,"rules").sourceArrayValue())if(atEvidence(rule,"id").as_string().view()==role.view())valid=true;enforceEvidenceLazy(valid,[&]{return "Unknown material role override: "+std::string(role.view());},308);}
        bool active=atEvidence(original,"active").as_bool(),stationary=overrideRecord&&getEvidence(*overrideRecord,"static",false).as_bool();
        if (!overridden) {
            const auto tokens=nameTokens(atEvidence(original,"name").as_string());
            const auto neckline=[](const std::string& label) {
                static const std::regex pattern("(^|_)(collar|lapel|neckline)(_|$)");
                return std::regex_search(label,pattern);
            };
            if (role.view()=="bodice" && (neckline(tokens) ||
                    std::ranges::any_of(ancestors,[&](auto label) { return neckline(nameTokens(label)); })))
                setEvidence(record,"neckline",true);
            static const std::regex prop("(^|_)(fan|wand|parasol|umbrella|扇|扇子|団扇|杖|傘)(_|$)");
            if (role.empty() && std::regex_search(tokens,prop)) setEvidence(record,"handheld_candidate",true);
        }
        setEvidence(record,"static",stationary||!active||role.view()=="background");setEvidence(record,"role",core::settings::SettingsString(role));setEvidence(record,"feature",core::settings::SettingsString(feature));
        setEvidence(record,"semantic_source",overridden?literalEvidence("explicit_override"):literalEvidence("model_name_and_ancestry_candidate"));
        const auto lowerName = io::imageexport::detail::lowerExtension(atEvidence(original,"name").as_string());
        std::string lower(lowerName.view());
        std::replace(lower.begin(),lower.end(),'-','_');compat::RetainedStringSlice side;
        for(auto token:split(lower,'_')){if(token=="l"||token=="left")side=compat::RetainedString::fromStaticLiteral("L");if(token=="r"||token=="right")side=compat::RetainedString::fromStaticLiteral("R");}
        setEvidence(record,"side_hint",core::settings::SettingsString(overrideRecord?ngRigString(*overrideRecord,stringLiteralEvidence("side"),side):side));materials.append(record);explicitRole.append(overridden);
    }
    compat::Slice<Point2> faceSupport,footSupport;
    phase = "face and foot support";
    auto supportBounds=[](compat::Slice<Point2> points){const double inf=std::numeric_limits<double>::infinity();std::array<double,4>b{inf,inf,-inf,-inf};for(auto p:points)for(std::size_t i=0;i<2;++i){b[i]=dmin(b[i],p[i]);b[i+2]=dmax(b[i+2],p[i]);}return b;};
    // Assess complete alpha support in an anatomical frame before proximal inheritance.
    // Names propose anchors; spatial evidence decides whether unlabelled surfaces belong
    // to the head or trunk. Explicit user assignments always take precedence.
    compat::Slice<Point2> torsoSupport;
    for(auto m:materials)if(!atEvidence(m,"static").as_bool()&&
        atEvidence(m,"role").as_string().view()=="torso")torsoSupport.append(ngRigPoints(atEvidence(m,"cloud")));
    const auto fractionInside=[](compat::Slice<Point2> cloud,const std::array<double,4>& box) {
        double count=0;
        for(auto p:cloud)if(p[0]>=box[0]&&p[0]<=box[2]&&p[1]>=box[1]&&p[1]<=box[3])++count;
        return cloud.empty()?0.:count/cloud.size();
    };
    const auto compactRearCoverage = [&](compat::Slice<Point2> cloud, const std::array<double,4>& bounds,
                                         compat::Slice<Point2> faceCloud, const std::array<double,4>& face) {
        const double fw=face[2]-face[0], fh=face[3]-face[1];
        const double width=bounds[2]-bounds[0], height=bounds[3]-bounds[1];
        if (fw<=0 || fh<=0 || width<=.8*fw || width>=1.8*fw ||
            height<=.8*fh || height>=1.8*fh || bounds[1]>=face[1]+.1*fh) return 0.;
        const std::array<double,4> headBox{face[0]-.4*fw,face[1]-.6*fh,
            face[2]+.4*fw,face[3]+.35*fh};
        if (fractionInside(cloud,headBox)<=.95) return 0.;
        return fractionInside(faceCloud,bounds);
    };
    struct FaceCandidate {
        std::size_t index;
        compat::Slice<Point2> cloud;
        compat::Slice<Point2> samples;
        std::array<double,4> bounds;
        compat::Slice<double> drawOrder;
    };
    std::vector<FaceCandidate> faces;
    for (std::size_t i=0; i<materials.size(); ++i) {
        const auto material=materials[i];
        const auto fields=material.sourceObjectRef();
        if (atEvidence(material,"static").as_bool() || atEvidence(material,"role").as_string().view()!="face" ||
            fields.if_contains("receiver")) continue;
        const auto* solid=fields.if_contains("draw_order_cloud");
        if (!solid || !fields.if_contains("alpha_runs_128") || !fields.if_contains("texture_size") ||
            !fields.if_contains("source_root_mapping")) continue;
        auto cloud=ngRigPoints(*solid);
        if (cloud.empty()) continue;
        auto order=ngRigNumbers(getEvidence(material,"draw_order_zsort_path",JsonArray{}));
        if (order.empty()) continue;
        compat::Slice<Point2> samples;
        const auto stride=1+(cloud.size()-1)/1024;
        for (std::size_t j=0; j<cloud.size(); j+=stride) samples.append(cloud[j]);
        faces.push_back({i,cloud,samples,supportBounds(cloud),order});
    }
    // Reconsider a name-based face candidate before it can define the face outline.
    // A nearly coincident skin variant does not have the exposed area of a rear cap.
    for (const auto& rear : faces) {
        if (explicitRole[rear.index]) continue;
        auto& material=materials[rear.index];
        for (const auto& front : faces) {
            const auto end=std::min(rear.drawOrder.size(),front.drawOrder.size());
            const auto mismatch=std::mismatch(rear.drawOrder.begin(),rear.drawOrder.begin()+end,front.drawOrder.begin());
            if (mismatch.first==rear.drawOrder.begin()+end || *mismatch.first<=*mismatch.second) continue;
            if (compactRearCoverage(rear.cloud,rear.bounds,front.cloud,front.bounds)<=.8) continue;
            const auto skin=materials[front.index];
            const double covered=observation::ngRigAlphaCoverage(material,front.samples);
            if (covered<=.90 || observation::ngRigAlphaCoverage(skin,rear.samples)>=.85) continue;
            setEvidence(material,"role",literalEvidence("hair_back"));
            setEvidence(material,"semantic_source",literalEvidence("rear_surface_behind_face"));
            setEvidence(material,"anatomical_support_fraction",covered);
            setEvidence(material,"support_part",atEvidence(skin,"uuid"));
            break;
        }
    }
    for (auto material : materials) {
        if (atEvidence(material,"static").as_bool()) continue;
        const auto role=atEvidence(material,"role").as_string().view();
        if (role=="face") faceSupport.append(ngRigPoints(atEvidence(material,"cloud")));
        if (role=="foot") footSupport.append(ngRigPoints(atEvidence(material,"cloud")));
    }
    // A disc clipped by a wider eye aperture is an iris, even when its name says
    // "eyeball". The mask source, not that ambiguous name, defines the eye corners.
    if(!faceSupport.empty()) {
        const auto face=supportBounds(faceSupport);const double fw=face[2]-face[0],fh=face[3]-face[1];
        classifyLegGeometry(materials, overrides, face);
        classifyFacialGeometry(materials, overrides, face);
        if (fw > 0. && fh > 0.) {
            // A long, narrow surface descending from shoulder height on each
            // side can supply an arm when neither arm was classified upstream.
            std::array<bool,2> hasArm{};
            std::array<std::size_t,2> armCandidate{materials.size(),materials.size()};
            std::array<double,2> bestArm{};
            std::array<std::vector<Point2>,2> distalAnchors;
            const double center=std::midpoint(face[0],face[2]);
            for (auto material : materials) {
                if (atEvidence(material,"static").as_bool() || atEvidence(material,"role").as_string().view()!="hand")
                    continue;
                const auto cloud=ngRigPoints(atEvidence(material,"cloud"));
                if (cloud.empty()) continue;
                const auto b=supportBounds(cloud);
                if (b[2]-b[0]<.16*fw || b[2]-b[0]>.78*fw ||
                    b[3]-b[1]<.15*fh || b[3]-b[1]>.60*fh) continue;
                const Point2 point{std::midpoint(b[0],b[2]),std::midpoint(b[1],b[3])};
                distalAnchors[point[0]<center ? 0 : 1].push_back(point);
            }
            for (std::size_t i=0; i<materials.size(); ++i) {
                auto material=materials[i];
                if (atEvidence(material,"static").as_bool()) continue;
                const auto role=atEvidence(material,"role").as_string().view();
                const auto cloud=ngRigPoints(atEvidence(material,"cloud"));
                if (cloud.empty()) continue;
                const auto b=supportBounds(cloud);
                const auto middle=std::midpoint(b[0],b[2]);
                const std::size_t side=middle<center ? 0 : 1;
                if (role=="arm") hasArm[side]=true;
                if (explicitRole[i] || (!role.empty() && role!="chest_accessory") ||
                    evidenceObject(material).if_contains("receiver")) continue;
                const double h=b[3]-b[1], w=b[2]-b[0];
                if (b[1]<face[1]+.74*fh || b[1]>face[1]+1.75*fh || h<1.12*fh || h>2.9*fh ||
                    w<.19*fw || w>.98*fw || w>.48*h ||
                    (side==0 ? b[2]>face[0]+.24*fw : b[0]<face[2]-.24*fw)) continue;
                double score=h/w;
                if (!distalAnchors[side].empty()) {
                    Point2 end{0.,0.};
                    std::size_t count=0;
                    for (const auto point : cloud) if (point[1]>b[3]-.12*h) {
                        end[0]+=point[0]; end[1]+=point[1]; ++count;
                    }
                    for (auto& value : end) value/=count;
                    double distance=INFINITY;
                    for (const auto hand : distalAnchors[side])
                        distance=std::min(distance,std::hypot((hand[0]-end[0])/fw,(hand[1]-end[1])/fh));
                    score-=4.*distance;
                }
                if (score>bestArm[side]) { bestArm[side]=score; armCandidate[side]=i; }
            }
            if (armCandidate[0]!=materials.size() && armCandidate[1]!=materials.size())
                for (std::size_t side=0; side<hasArm.size(); ++side) {
                    if (hasArm[side]) continue;
                    auto& arm=materials[armCandidate[side]];
                    setEvidence(arm,"role",literalEvidence("arm"));
                    setEvidence(arm,"semantic_source",literalEvidence("bilateral_arm_alpha_support"));
                }
            // A decorated garment or prop can carry its own eyes and mouth.
            // Candidate labels cannot make artwork outside the head define its landmarks.
            const std::array<double, 4> facialRegion{
                face[0] - .15 * fw, face[1] - .15 * fh,
                face[2] + .15 * fw, face[3] + .15 * fh};
            for (std::size_t i = 0; i < materials.size(); ++i) {
                auto& material = materials[i];
                if (explicitRole[i] || atEvidence(material, "static").as_bool()) continue;
                const auto role = atEvidence(material, "role").as_string().view();
                const auto feature = atEvidence(material, "feature").as_string().view();
                if (role != "face_feature" && feature.empty()) continue;
                auto* overrideRecord = evidenceObject(overrides).if_contains(
                    atEvidence(material, "path").as_string().view());
                if (overrideRecord && evidenceObject(*overrideRecord).if_contains("feature")) continue;
                const auto cloud = ngRigPoints(atEvidence(material, "cloud"));
                if (fractionInside(cloud, facialRegion) >= .5) continue;
                setEvidence(material, "feature", literalEvidence(""));
                if (role == "face_feature") setEvidence(material, "role", literalEvidence(""));
            }
            classifyWaistOrnaments(materials,overrides,face,supportBounds);
        }
        for(std::size_t i=0;i<materials.size();++i) {
            auto& iris=materials[i];const auto feature=atEvidence(iris,"feature").as_string().view();
            auto receiver=evidenceObject(iris).if_contains("receiver");
            if(!receiver||(feature!="iris"&&feature!="sclera")||atEvidence(iris,"static").as_bool())continue;
            auto override=evidenceObject(overrides).if_contains(atEvidence(iris,"path").as_string().view());
            if(explicitRole[i]||(override&&evidenceObject(*override).if_contains("feature")))continue;
            for(std::size_t j=0;j<materials.size();++j)if(atEvidence(materials[j],"uuid")==*receiver) {
                auto& base=materials[j];auto baseOverride=evidenceObject(overrides).if_contains(atEvidence(base,"path").as_string().view());
                const auto baseFeature=atEvidence(base,"feature").as_string().view();
                if(explicitRole[j]||(baseOverride&&evidenceObject(*baseOverride).if_contains("feature"))||
                    (!baseFeature.empty()&&baseFeature!="sclera")||atEvidence(base,"static").as_bool())break;
                const auto a=supportBounds(ngRigPoints(atEvidence(iris,"cloud")));
                const auto b=supportBounds(ngRigPoints(atEvidence(base,"cloud")));
                const double aw=a[2]-a[0],ah=a[3]-a[1],bw=b[2]-b[0],bh=b[3]-b[1];
                if(bw<=0||bh<=0||bw>.45*fw||bh>.4*fh||aw<.2*bw||aw>1.1*bw||ah>2*bh||
                    b[0]<face[0]||b[2]>face[2]||b[1]<face[1]||b[3]>face[3]||
                    (a[0]+a[2])*.5<b[0]||(a[0]+a[2])*.5>b[2])break;
                setEvidence(base,"role",literalEvidence("face_feature"));setEvidence(base,"feature",literalEvidence("sclera"));
                setEvidence(base,"semantic_source",literalEvidence("eye_aperture_clipping_base"));
                setEvidence(iris,"feature",literalEvidence("iris"));
                setEvidence(iris,"semantic_source",literalEvidence("iris_clipped_to_eye_aperture"));
                break;
            }
        }
    }
    // Freeze broad, cross-trunk panels before classifying their trim. A
    // newly attached piece must never become a host for its neighbours.
    struct PanelEdge { std::size_t index; double bottom; };
    std::vector<PanelEdge> edges;
    if (!torsoSupport.empty()) {
        const auto body=supportBounds(torsoSupport);
        const double bw=body[2]-body[0],bh=body[3]-body[1];
        for (std::size_t i=0;i<materials.size();++i) {
            const auto& panel=materials[i];
            if (atEvidence(panel,"static").as_bool() || atEvidence(panel,"role").as_string().view()!="bodice" ||
                    panel.sourceObjectRef().if_contains("receiver") || panel.sourceObjectRef().if_contains("neckline"))
                continue;
            const auto box=supportBounds(ngRigPoints(atEvidence(panel,"cloud")));
            if (box[0]<=body[0]+.15*bw && box[2]>=body[2]-.15*bw &&
                    box[3]>body[1]+.2*bh && box[3]<body[1]+.65*bh)
                edges.push_back({i,box[3]});
        }
    }
    std::vector<bool> chestStrap(materials.size());
    for(std::size_t i=0;i<materials.size();++i) {
        auto& m=materials[i];if(explicitRole[i]||atEvidence(m,"static").as_bool())continue;
        const auto role=atEvidence(m,"role").as_string().view();
        const auto cloud=ngRigPoints(atEvidence(m,"cloud"));if(cloud.empty())continue;
        const auto b=supportBounds(cloud);const double width=b[2]-b[0],height=b[3]-b[1];
        if(width<=0||height<=0)continue;
        // Compact support enclosing the face is a head surface, not a trunk surface.
        // Long hair, isolated facial details and small accessories fail these bounds.
        if(role.empty()&&!faceSupport.empty()) {
            const auto face=supportBounds(faceSupport);
            const double covered=compactRearCoverage(cloud,b,faceSupport,face);
            // A translucent multiply layer with the face's footprint can be its
            // shading even when the imported artwork has no clipping metadata.
            if (covered>.8 && getEvidence(m,"multiply_layer",false).as_bool() &&
                !evidenceObject(m).if_contains("receiver") && !faces.empty() &&
                getEvidence(m,"alpha_runs_128",JsonArray{}).sourceArrayValue().empty()) {
                std::optional<std::size_t> host;
                for (const auto& candidate : faces) {
                    auto skin=materials[candidate.index];
                    if (atEvidence(skin,"role").as_string().view()!="face") continue;
                    const auto bounds=ngRigNumbers(atEvidence(skin,"bounds"));
                    const auto layer=ngRigNumbers(atEvidence(m,"bounds"));
                    bool aligned=true;
                    for (std::size_t j=0;j<4;++j)
                        aligned &= std::abs(layer[j]-bounds[j])<=.08*(bounds[2+j%2]-bounds[j%2]);
                    if (!aligned || observation::ngRigAlphaCoverage(skin,cloud)<.9) continue;
                    if (host) { host.reset(); break; }
                    host=candidate.index;
                }
                if (host) {
                    setEvidence(m,"role",literalEvidence("face_feature"));
                    setEvidence(m,"support_part",atEvidence(materials[*host],"uuid"));
                    setEvidence(m,"semantic_source",literalEvidence("translucent_face_shading"));
                    continue;
                }
            }
            if(covered>.8) {
                setEvidence(m,"role",literalEvidence("hair_back"));
                setEvidence(m,"semantic_source",literalEvidence("compact_surface_encloses_face"));
                setEvidence(m,"anatomical_support_fraction",covered);
                continue;
            }
            const double fw=face[2]-face[0],fh=face[3]-face[1];
            if (fw>0. && fh>0. && width>.06*fw && width<.64*fw &&
                height>.08*fh && height<.55*fh && width/height>.35 && width/height<2.6) {
                const double x=std::midpoint(b[0],b[2]),y=std::midpoint(b[1],b[3]);
                const auto edge=x<std::midpoint(face[0],face[2])?face[0]:face[2];
                const std::array<double,4> earZone{edge-.29*fw,face[1]+.28*fh,
                    edge+.29*fw,face[1]+.94*fh};
                if (std::abs(x-edge)<.22*fw && y>face[1]+.43*fh && y<face[1]+.82*fh &&
                    fractionInside(cloud,earZone)>.75) {
                    setEvidence(m,"role",literalEvidence("headwear"));
                    setEvidence(m,"semantic_source",literalEvidence("compact_lateral_ear_accessory"));
                    continue;
                }
            }
        }
        if(torsoSupport.empty())continue;
        const auto body=supportBounds(torsoSupport);
        const double bw=body[2]-body[0],bh=body[3]-body[1];if(bw<=0||bh<=0)continue;
        const double overlap=dmin(b[2],body[2])-dmax(b[0],body[0]);
        // A continuous yoke spans the neck opening and both shoulders. A pair
        // of disconnected sleeves can span the same box without this bridge.
        if (role=="sleeve" && !evidenceObject(m).if_contains("receiver") &&
                overlap>.5*bw && b[3]<body[1]+.55*bh && b[3]>body[1]) {
            const auto center=std::midpoint(body[0],body[2]);
            std::size_t left=0,right=0;
            for (const auto p : cloud) {
                left+=p[0]<center-.1*bw;
                right+=p[0]>center+.1*bw;
            }
            if (std::min(left,right)>.15*cloud.size()) {
                double support=0.;
                for (const auto& neck : materials) {
                    if (atEvidence(neck,"static").as_bool() ||
                            atEvidence(neck,"role").as_string().view()!="neck") continue;
                    const auto samples=ngRigPoints(atEvidence(neck,"cloud"));
                    if (!samples.empty())
                        support=std::max(support,observation::ngRigAlphaCoverage(m,samples));
                }
                if (support>.25) {
                    setEvidence(m,"role",literalEvidence("bodice"));
                    setEvidence(m,"neckline",true);
                    setEvidence(m,"semantic_source",literalEvidence("shoulder_yoke_support"));
                    setEvidence(m,"anatomical_support_fraction",support);
                    continue;
                }
            }
        }
        const std::array<double,4> chestBox{body[0]-.12*bw,body[1]-.08*bh,
            body[2]+.12*bw,body[1]+.65*bh};
        // A generic body folder supplies only a fallback. Keep named parts,
        // clipping receivers and explicit assignments out of these tests.
        const bool inherited=role=="chest_accessory" && semanticRole(atEvidence(m,"name").as_string(),{}).empty();
        if ((role.empty() || inherited) && !m.sourceObjectRef().if_contains("receiver") &&
                !faceSupport.empty() && b[1]>supportBounds(faceSupport)[3] && b[3]<body[3]) {
            // A piece hanging from the lower edge can overlap an arm over
            // its entire length. Check the buried seam, not its free end.
            std::size_t host=materials.size();
            double coverage=.9;
            for (const auto& edge : edges) {
                const auto& panel=materials[edge.index];
                if (b[1]>=edge.bottom || edge.bottom>=b[1]+.5*height || !inFront(panel,m)) continue;
                compat::Slice<Point2> seam;
                for (auto p : cloud) if (p[1]<=b[1]+.1*height) seam.append(p);
                if (seam.size()<3) continue;
                const auto area=observation::ngRigAlphaCoverage(panel,seam,
                    compat::RetainedString::fromStaticLiteral("alpha_runs_32"));
                if (area>coverage) { host=edge.index; coverage=area; }
            }
            if (host!=materials.size()) {
                setEvidence(m,"role",literalEvidence("bodice"));
                setEvidence(m,"semantic_source",literalEvidence("garment_edge_attachment"));
                setEvidence(m,"support_part",atEvidence(materials[host],"uuid"));
                setEvidence(m,"anatomical_support_fraction",coverage);
                continue;
            }
            // A diagonal strap can have a broad box with little actual paint.
            // Route it to whole-surface coverage before classifying a lobe.
            if (height>.16*bh && width<height && fractionInside(cloud,chestBox)>.94) {
                const auto size=ngRigNumbers(getEvidence(m,"texture_size",JsonArray{}));
                const auto runs=getEvidence(m,"alpha_runs_32",JsonArray{}).sourceArrayValue();
                double area=0.;
                for (std::size_t j=1;j<runs.size();j+=2) area+=ngRigNumber(runs[j]);
                if (width<.5*height || (size.size()==2 && area>0 && area<.2*size[0]*size[1])) {
                    chestStrap[i]=true;
                    if (inherited) setEvidence(m,"role",literalEvidence(""));
                    continue;
                }
            }
        }
        // An upper-trunk lobe must have area and remain within the chest region.
        // Small ornaments, thin cords and laterally extending arms are excluded.
        if((role.empty()||role=="bodice")&&fractionInside(cloud,chestBox)>.94&&
            width>.25*bw&&width<1.2*bw&&height>.16*bh&&height<.65*bh&&
            overlap>.75*width&&width/height>.5&&width/height<4.) {
            setEvidence(m,"role",literalEvidence("bodice"));
            setEvidence(m,"semantic_source",literalEvidence("upper_trunk_surface_support"));
            setEvidence(m,"anatomical_support_fraction",fractionInside(cloud,chestBox));
            continue;
        }
        // Require alpha support through successive chest/waist bands. A bounding
        // box alone cannot distinguish a continuous dress from disconnected panels.
        if(role.empty()||role=="skirt"||role=="skirt_back"||role=="apron") {
            bool continuous=true;
            for(int band=0;band<5;++band) {
                compat::Slice<double> xs;
                const double low=body[1]+(.15+.1*band)*bh;
                for(auto p:cloud)if(p[1]>=low&&p[1]<low+.1*bh)xs.append(p[0]);
                if(xs.size()<3||quantile(xs,.9)-quantile(xs,.1)<.35*bw)continuous=false;
            }
            if(continuous&&b[1]<body[1]+.25*bh&&b[3]>body[1]+.65*bh&&
                overlap>.6*bw&&width<2*bw) {
                setEvidence(m,"role",literalEvidence("bodice"));
                setEvidence(m,"semantic_source",literalEvidence("continuous_garment_covers_torso"));
            }
        }
    }
    // A lock in front of the rear cap can hang on either side of the ear.
    // Resolve its own silhouette before inheriting the role of nearby hair.
    if (!faceSupport.empty()) {
        const auto face=supportBounds(faceSupport);
        const double fw=face[2]-face[0],fh=face[3]-face[1],center=std::midpoint(face[0],face[2]);
        struct RearCap {
            Json material;
            compat::Slice<double> order;
        };
        std::vector<RearCap> caps;
        for (const auto& material : materials) {
            if (atEvidence(material,"static").as_bool() ||
                atEvidence(material,"role").as_string().view()!="hair_back" ||
                material.sourceObjectRef().if_contains("receiver")) continue;
            const auto b=ngRigNumbers(atEvidence(material,"bounds"));
            if (b[0]>center-.30*fw || b[2]<center+.30*fw ||
                b[1]>face[1]+.20*fh || b[3]<face[1]+.45*fh) continue;
            auto order=ngRigNumbers(getEvidence(material,"draw_order_zsort_path",JsonArray{}));
            if (!order.empty()) caps.push_back({material,std::move(order)});
        }
        if (fw>0. && fh>0. && !caps.empty()) for (std::size_t i=0;i<materials.size();++i) {
            auto& material=materials[i];
            if (explicitRole[i] || atEvidence(material,"static").as_bool() ||
                evidenceObject(material).if_contains("receiver")) continue;
            const auto role=atEvidence(material,"role").as_string().view();
            if (!role.empty() && role!="hair_front" && role!="hair_back") continue;
            const auto order=ngRigNumbers(getEvidence(material,"draw_order_zsort_path",JsonArray{}));
            if (order.empty()) continue;
            const auto* strong=evidenceObject(material).if_contains("draw_order_cloud");
            if (!strong) continue;
            const auto cloud=ngRigPoints(*strong);
            if (cloud.empty()) continue;
            const auto b=supportBounds(cloud);
            const double width=b[2]-b[0],height=b[3]-b[1];
            if (width<.07*fw || width>.65*fw || height<.52*fh || height<1.3*width ||
                b[1]>face[1]+.47*fh || b[3]<face[1]+.72*fh) continue;
            const double side=std::midpoint(b[0],b[2])<center ? -1. : 1.;
            std::size_t lateral=0;
            compat::Slice<Point2> roots;
            const double end=std::min(b[1]+.28*height,face[1]+.58*fh);
            const auto stride=1+(cloud.size()-1)/512;
            for (std::size_t j=0;j<cloud.size();++j) {
                const auto p=cloud[j];
                const double x=side*(p[0]-center);
                if (x>.07*fw) ++lateral;
                if (j%stride==0 && p[1]<=end && x>=.18*fw && x<=.70*fw) roots.append(p);
            }
            if (lateral<.90*cloud.size() || roots.size()<3) continue;
            double overlap=0.;
            Json support;
            for (const auto& cap : caps) {
                const auto length=std::min(order.size(),cap.order.size());
                const auto mismatch=std::mismatch(order.begin(),order.begin()+length,cap.order.begin());
                if (mismatch.first==order.begin()+length || *mismatch.first>=*mismatch.second) continue;
                const auto covered=observation::ngRigAlphaCoverage(cap.material,roots);
                if (covered>overlap) {
                    overlap=covered;
                    support=atEvidence(cap.material,"uuid");
                }
            }
            if (overlap<.25) continue;
            setEvidence(material,"role",literalEvidence("hair_side"));
            setEvidence(material,"semantic_source",literalEvidence("lateral_lock_in_front_of_rear_cap"));
            setEvidence(material,"anatomical_support_fraction",overlap);
            setEvidence(material,"support_part",support);
        }
    }
    // A single U-shaped painting can cover the roots on both temples.
    // Its width rules out the unilateral lock test above, but it belongs
    // between the face and those roots, not on the posterior scalp.
    if (!faceSupport.empty()) {
        const auto face=supportBounds(faceSupport);
        const double fw=face[2]-face[0],fh=face[3]-face[1],middle=std::midpoint(face[0],face[2]);
        for (std::size_t i=0;i<materials.size();++i) {
            auto& cap=materials[i];
            if (explicitRole[i] || atEvidence(cap,"static").as_bool() ||
                    atEvidence(cap,"role").as_string().view()!="hair_back" ||
                    evidenceObject(cap).if_contains("receiver")) continue;
            const auto cloud=ngRigPoints(getEvidence(cap,"draw_order_cloud",JsonArray{}));
            if (cloud.empty()) continue;
            const auto b=supportBounds(cloud);
            if (b[0]>=middle-.3*fw || b[2]<=middle+.3*fw || b[1]>face[1]+.2*fh ||
                    b[3]<face[1]+.6*fh || b[3]>face[3]+.25*fh) continue;
            std::size_t lower=0,central=0;
            for (const auto p : cloud) if (p[1]>std::midpoint(face[1],face[3])) {
                ++lower;
                if (std::abs(p[0]-middle)<.2*fw) ++central;
            }
            if (!lower || central*2>=lower) continue;
            bool behindFace=false,overScalp=false,left=false,right=false;
            std::vector<std::size_t> locks;
            for (std::size_t j=0;j<materials.size();++j) {
                const auto& layer=materials[j];
                if (j==i || atEvidence(layer,"static").as_bool() ||
                        layer.sourceObjectRef().if_contains("receiver")) continue;
                const auto role=atEvidence(layer,"role").as_string().view();
                if (role=="face" && inFront(layer,cap)) behindFace=true;
                if ((role!="hair_back" && role!="hair_side") || !inFront(cap,layer)) continue;
                const auto samples=ngRigPoints(getEvidence(layer,"draw_order_cloud",JsonArray{}));
                if (samples.empty()) continue;
                const auto box=supportBounds(samples);
                if (role=="hair_back") {
                    if (box[0]<middle && box[2]>middle && box[3]>b[3]) overScalp=true;
                    continue;
                }
                if (box[1]<face[1] || box[1]>=b[3] || box[3]<=b[3]) continue;
                compat::Slice<Point2> roots;
                for (const auto p : samples)
                    if (p[1]<=box[1]+.17*fh) roots.append(p);
                if (observation::ngRigAlphaCoverage(cap,roots)<=.5) continue;
                const auto x=std::midpoint(box[0],box[2]);
                left|=x<middle;
                right|=x>middle;
                locks.push_back(j);
            }
            if (!behindFace || !overScalp || !left || !right) continue;
            setEvidence(cap,"role",literalEvidence("hair_side"));
            setEvidence(cap,"semantic_source",literalEvidence("bilateral_temple_cover"));
            for (const auto j : locks)
                setEvidence(materials[j],"hair_root_cover",atEvidence(cap,"uuid"));

            // A lateral ornament can extend beyond the silhouette. Its contact
            // with the covered roots determines its support, even if most of
            // its pixels lie outside the painted hair. Keep crown pieces and
            // ornaments lying over the face on their existing surfaces.
            for (std::size_t j=0;j<materials.size();++j) {
                auto& item=materials[j];
                if (explicitRole[j] || atEvidence(item,"static").as_bool() ||
                        atEvidence(item,"role").as_string().view()!="headwear" ||
                        item.sourceObjectRef().if_contains("receiver") ||
                        item.sourceObjectRef().if_contains("support_part") || !inFront(item,cap)) continue;
                const auto points=ngRigPoints(getEvidence(item,"draw_order_cloud",JsonArray{}));
                if (points.empty()) continue;
                const auto box=supportBounds(points);
                if (!(box[2]<face[0] || box[0]>face[2]) || box[1]<face[1] || box[3]>b[3]) continue;
                double coverage=observation::ngRigAlphaCoverage(cap,points);
                for (const auto lock : locks)
                    coverage=std::max(coverage,observation::ngRigAlphaCoverage(materials[lock],points));
                if (coverage<.05) continue;
                setEvidence(item,"support_part",atEvidence(cap,"uuid"));
                setEvidence(item,"anatomical_support_fraction",coverage);
                setEvidence(item,"semantic_source",literalEvidence("temple_hair_attachment"));
            }
        }
    }
    // Resolve head-rooted trailing surfaces before a generic tail is attached to the pelvis.
    // Use upper alpha support and connected continuation, including anonymously named parts.
    if(!faceSupport.empty()) {
        const auto face=supportBounds(faceSupport);
        const double fw=face[2]-face[0],fh=face[3]-face[1],cell=fw*.035;
        double faceOrder=0;
        for(auto m:materials)if(atEvidence(m,"role").as_string().view()=="face")
            faceOrder=dmax(faceOrder,ngRigNumber(getEvidence(m,"source_order",0.)));
        std::set<std::pair<int,int>> support;
        auto addSupport=[&](const compat::Slice<Point2>& cloud) {
            for(auto p:cloud)support.emplace(static_cast<int>(std::floor(p[0]/cell)),static_cast<int>(std::floor(p[1]/cell)));
        };
        if(cell>0&&fh>0)for(std::size_t pass=0;pass<materials.size();++pass) {
            bool changed=false;
            for(std::size_t i=0;i<materials.size();++i) {
                auto& m=materials[i];if(explicitRole[i]||atEvidence(m,"static").as_bool())continue;
                const auto role=atEvidence(m,"role").as_string().view();
                if(role!="tail"&&!role.empty())continue;
                auto cloud=ngRigPoints(atEvidence(m,"cloud"));if(cloud.empty())continue;
                const auto b=supportBounds(cloud);const double height=b[3]-b[1],width=b[2]-b[0];
                if(height<.7*fh||width<.08*fw||width>3*fw||b[1]>face[3]-.1*fh||
                    ngRigNumber(getEvidence(m,"source_order",0.))>=faceOrder)continue;
                const std::array<double,4> rootBox{face[0]-.5*fw,face[1]-.7*fh,face[2]+.5*fw,face[1]+.45*fh};
                const double rootFraction=fractionInside(cloud,rootBox);
                bool attached=b[1]<face[1]+.25*fh&&rootFraction>.06;
                double connected=0,count=0;
                if(!attached&&!support.empty())for(auto p:cloud)if(p[1]<b[1]+.2*height) {
                    ++count;const int x=static_cast<int>(std::floor(p[0]/cell)),y=static_cast<int>(std::floor(p[1]/cell));
                    bool hit=false;
                    for(int dx=-1;dx<=1&&!hit;++dx)for(int dy=-1;dy<=1;++dy)
                        if(support.contains({x+dx,y+dy})){hit=true;break;}
                    if(hit)++connected;
                }
                if(!attached&&(count==0||connected/count<.6))continue;
                setEvidence(m,"role",literalEvidence("hair_back"));
                setEvidence(m,"semantic_source",literalEvidence("head_rooted_connected_trailing_surface"));
                setEvidence(m,"anatomical_support_fraction",attached?rootFraction:connected/count);
                addSupport(cloud);changed=true;
            }
            if(!changed)break;
        }
    }
    if(!faceSupport.empty()&&!footSupport.empty()) {
        auto fb=supportBounds(faceSupport),feet=supportBounds(footSupport);compat::Slice<double> footY;for(auto p:footSupport)footY.append(p[1]);
        for(auto& m:materials)if(!atEvidence(m,"static").as_bool()&&atEvidence(m,"role").as_string().view()=="ear") {auto b=supportBounds(ngRigPoints(atEvidence(m,"cloud")));
            if(b[2]-b[0]>4*(fb[2]-fb[0])&&b[3]-b[1]>.85*(feet[3]-fb[1])&&b[3]>=quantile(footY,.5)&&ngRigNumber(getEvidence(m,"opaque_perimeter_coverage",0.))>=.65){setEvidence(m,"static",true);setEvidence(m,"semantic_source",literalEvidence("full_body_backdrop_alpha_perimeter"));}}
    }
    phase = "clipping groups";
    ngRigPropagateClippingStatic(materials,getEvidence(observation,"groups",JsonArray{}).sourceArrayValue());
    // D leaves out-of-range floating conversions unspecified. Avoid C++ UB there.
    auto id32=[](Json v){auto x=ngRigNumber(v);return x>=0&&x<4294967296.?static_cast<std::uint32_t>(x):UINT32_MAX;};
    UnsignedEvidenceMap<std::uint32_t,std::size_t> byId;for(std::size_t i=0;i<materials.size();++i)byId[id32(atEvidence(materials[i],"uuid"))]=i;
    compat::Slice<bool> visiting,resolved;visiting.resize(materials.size());resolved.resize(materials.size());
    const auto inherit=[&](auto&& self,std::size_t i) -> void {
        if(resolved[i]||visiting[i])return;visiting[i]=true;
        if(!explicitRole[i])if(auto receiver=evidenceObject(materials[i]).if_contains("receiver"))if(auto target=byId.find(id32(*receiver));target!=byId.end()) {
            self(self,target->second);auto role=atEvidence(materials[target->second],"role").as_string();
            if(!role.empty()&&role.view()!="background") {setEvidence(materials[i],"role",role);auto featureOverride=evidenceObject(overrides).if_contains(atEvidence(materials[i],"path").as_string().view());
                bool explicitFeature=featureOverride&&evidenceObject(*featureOverride).if_contains("feature");
                if(!explicitFeature&&atEvidence(materials[i],"feature").as_string().empty())setEvidence(materials[i],"feature",atEvidence(materials[target->second],"feature"));
                setEvidence(materials[i],"semantic_source",literalEvidence("imported_clipping_receiver"));}
        }
        visiting[i]=false;resolved[i]=true;
    };
    for(std::size_t i=0;i<materials.size();++i)inherit(inherit,i);
    // Use the same token boundaries for PSD folders and qualified layer labels.
    // Only classified panels can supply a clothing family. A root still has to
    // touch the panel, even if both labels have the same prefix.
    const auto familyPath=[](Json item) {
        const auto path=atEvidence(item,"path").as_string();
        const auto slash=path.view().find_last_of('/');
        std::string result;
        if (slash!=std::string_view::npos && slash>0)
            result=nameTokens(path.slice(path.view().front()=='/' ? 1 : 0,slash));
        if (!result.empty()) result+='/';
        result+=nameTokens(atEvidence(item,"name").as_string());
        return result;
    };
    std::vector<std::string> families;
    for (const auto& item:materials) families.push_back(familyPath(item));
    const auto panelPrefix=[](std::string_view path) {
        const auto last=path.find_last_of('_');
        if (last!=std::string_view::npos) {
            const auto token=path.substr(last+1);
            if (token=="l" || token=="r" || token=="left" || token=="right") return path.substr(0,last);
        }
        return path;
    };
    const auto garmentPanel=[](std::string_view role) {
        return role=="bodice" || role=="sleeve" || role=="waistwear" ||
            role=="skirt" || role=="skirt_back" || role=="apron";
    };
    struct Attachment {
        std::size_t index;
        std::string_view prefix;
        std::shared_ptr<AlphaSupportIndex> support;
    };
    struct PendingDetail {
        std::size_t index;
        compat::Slice<Point2> roots;
        double contact;
    };
    std::vector<Attachment> attachments;
    std::vector<PendingDetail> unresolved;
    compat::Slice<std::size_t> known;
    phase = "known material support";
    compat::Slice<std::shared_ptr<AlphaSupportIndex>> indices;
    for (std::size_t i=0;i<materials.size();++i) {
        const auto& m=materials[i];
        // A hanging ornament can overlap a skirt without supporting its trim.
        if (atEvidence(m,"static").as_bool() || atEvidence(m,"role").as_string().empty() ||
                atEvidence(m,"semantic_source").as_string().view()=="waist_ornament_family") continue;
        const auto cloud=ngRigPoints(atEvidence(m,"cloud"));
        if (!cloud.empty()) { known.append(i); indices.append(allocateAlphaSupportIndex(cloud)); }
    }
    for(std::size_t i=0;i<materials.size();++i) {
        phase = "spatial support: " + std::string(atEvidence(materials[i],"path").as_string().view());
        if(atEvidence(materials[i],"static").as_bool()||!atEvidence(materials[i],"role").as_string().view().empty())continue;ngRigCheckpoint(context);
        if(known.empty()){setEvidence(materials[i],"role",literalEvidence("local"));setEvidence(materials[i],"semantic_source",literalEvidence("local_mechanism_without_anatomy"));continue;}
        auto cloud=ngRigPoints(atEvidence(materials[i],"cloud"));compat::Slice<double> ys;for(auto p:cloud)ys.append(p[1]);auto threshold=quantile(ys,.05);
        compat::Slice<Point2> roots;for(auto p:cloud)if(p[1]<=threshold)roots.append(p);
        double best=std::numeric_limits<double>::infinity();std::size_t support=0;JsonArray ranked;
        const auto box=supportBounds(cloud);
        const auto contact=std::max(2.,.05*std::min(box[2]-box[0],box[3]-box[1]));
        // A held object's upper end can cover the face. Establish a grip on
        // the actual hand or arm paint before testing proximal decorations.
        if (getEvidence(materials[i],"handheld_candidate",false).as_bool()) {
            std::size_t grip=materials.size(),hits=0;
            for (std::size_t j=0;j<known.size();++j) {
                const auto candidate=known[j];
                const auto role=atEvidence(materials[candidate],"role").as_string().view();
                if (role!="hand" && role!="arm") continue;
                std::size_t count=0;
                for (auto point:cloud) if (indices[j]->distance(point)<=contact) ++count;
                if (count>hits) { hits=count; grip=candidate; }
            }
            if (hits>=3 && hits*100>=cloud.size()) {
                setEvidence(materials[i],"role",literalEvidence("hand"));
                setEvidence(materials[i],"support_part",atEvidence(materials[grip],"uuid"));
                setEvidence(materials[i],"semantic_source",literalEvidence("handheld_contact"));
                continue;
            }
        }
        std::size_t familyLength=0;
        double familyDistance=std::numeric_limits<double>::infinity();
        std::size_t panel=0;
        for(std::size_t j=0;j<known.size();++j) {auto candidate=known[j];ngRigCheckpoint(context);compat::Slice<double> distances;
            for(auto point:roots)distances.append(indices[j]->distance(point));auto distance=quantile(distances,.5);
            ranked.append(objectEvidence({{stringLiteralEvidence("part"),atEvidence(materials[candidate],"uuid")},{stringLiteralEvidence("distance"),distance}}));
            if(distance<best||(distance==best&&atEvidence(materials[candidate],"path").as_string().view()<atEvidence(materials[support],"path").as_string().view())){best=distance;support=candidate;}
            const auto role=atEvidence(materials[candidate],"role").as_string();
            if (!garmentPanel(role.view())) continue;
            const auto prefix=panelPrefix(families[candidate]);
            const auto& path=families[i];
            if (prefix.empty() || distance>contact || path.size()<=prefix.size() || !path.starts_with(prefix))
                continue;
            if (path[prefix.size()]!='_' && path[prefix.size()]!='/') continue;
            if (prefix.size()>familyLength || (prefix.size()==familyLength && distance<familyDistance)) {
                familyLength=prefix.size();
                familyDistance=distance;
                panel=candidate;
            }
        }
        if (familyLength) support=panel;
        sort(ranked,[](Json a,Json b){return ngRigNumber(atEvidence(a,"distance"))<ngRigNumber(atEvidence(b,"distance"));});
        setEvidence(materials[i],"support_candidates",ranked.slice(0,std::min<std::size_t>(4,ranked.size())));
        // The closest root can be hair painted behind the entire figure.
        // A crown attachment has no hanging lock below the temples. A strap
        // rooted below the jaw needs independent support on the upper trunk.
        auto& item=materials[i];
        // A lateral appendage painted behind the trunk can have a high
        // outer tip. Test the medial root against actual back coverage
        // before attributing it to an overlapping arm or lock of hair.
        if (!familyLength && !faceSupport.empty() && !torsoSupport.empty() &&
                !explicitRole[i] && !evidenceObject(item).if_contains("receiver") &&
                box[1]>supportBounds(faceSupport)[3]) {
            const auto body=supportBounds(torsoSupport);
            const double width=body[2]-body[0],height=body[3]-body[1];
            const double mid=std::midpoint(body[0],body[2]);
            const double side=std::midpoint(box[0],box[2])>mid ? 1. : -1.;
            const double inner=side*((side>0. ? box[0] : box[2])-mid);
            if (width>0. && height>0. && std::abs(inner)<.25*width && box[2]-box[0]>width &&
                    box[3]-box[1]>.25*height && box[3]<body[3]+.25*height) {
                compat::Slice<Point2> root;
                for (const auto p : cloud)
                    if (side*(p[0]-mid)<inner+.25*width) root.append(p);
                for (const auto j : known) {
                    const auto& trunk=materials[j];
                    if (root.size()<3 || atEvidence(trunk,"role").as_string().view()!="torso" ||
                            ngRigNumber(atEvidence(item,"source_order"))>=ngRigNumber(atEvidence(trunk,"source_order")))
                        continue;
                    const auto coverage=observation::ngRigAlphaCoverage(trunk,root,
                        compat::RetainedString::fromStaticLiteral("alpha_runs_32"),nullptr);
                    if (coverage<.75) continue;
                    setEvidence(item,"role",literalEvidence("chest_accessory"));
                    setEvidence(item,"support_part",atEvidence(trunk,"uuid"));
                    setEvidence(item,"semantic_source",literalEvidence("rear_torso_attachment"));
                    setEvidence(item,"anatomical_support_fraction",coverage);
                    break;
                }
                if (!atEvidence(item,"role").as_string().empty()) continue;
            }
        }
        // A cord rooted on a separate accessory keeps that attachment and
        // its own hanging sections even when the garment fills its silhouette.
        const auto supportRole=atEvidence(materials[support],"role").as_string().view();
        const bool accessoryContact=supportRole=="chest_accessory" && best<=contact;
        if (!familyLength && !faceSupport.empty() && !cloud.empty() && !explicitRole[i] &&
                !evidenceObject(item).if_contains("receiver") &&
                ((chestStrap[i] && !accessoryContact) || supportRole.starts_with("hair_"))) {
            const auto face=supportBounds(faceSupport);
            const double fw=face[2]-face[0],fh=face[3]-face[1];
            const double span=std::min(box[2],face[2])-std::max(box[0],face[0]);
            if (fw>0. && fh>0. && span>0. && box[1]<face[1] && box[3]>=face[1]-.5*fh &&
                    box[3]<face[1]+.6*fh && box[2]-box[0]<2.*fw) {
                setEvidence(item,"role",literalEvidence("headwear"));
                setEvidence(item,"semantic_source",literalEvidence("crown_accessory_support"));
                // A bow behind the scalp can overlap the fringe in projection.
                // Keep its accessory physics, but bind it to the covering scalp.
                const auto order=ngRigNumbers(getEvidence(item,"draw_order_zsort_path",JsonArray{}));
                double coverage=.5;
                if (!order.empty() && roots.size()>=3) for (const auto candidate : known) {
                    const auto& cap=materials[candidate];
                    if (atEvidence(cap,"role").as_string().view()!="hair_back" ||
                            cap.sourceObjectRef().if_contains("receiver")) continue;
                    const auto path=ngRigNumbers(getEvidence(cap,"draw_order_zsort_path",JsonArray{}));
                    const auto length=std::min(order.size(),path.size());
                    if (!length) continue;
                    const auto diff=std::mismatch(order.begin(),order.begin()+length,path.begin());
                    if (diff.first==order.begin()+length || *diff.first<=*diff.second) continue;
                    const auto scalp=ngRigPoints(atEvidence(cap,"cloud"));
                    if (compactRearCoverage(scalp,supportBounds(scalp),faceSupport,face)<=.8) continue;
                    const auto area=observation::ngRigAlphaCoverage(cap,roots);
                    if (area<=coverage) continue;
                    coverage=area;
                    setEvidence(item,"support_part",atEvidence(cap,"uuid"));
                    setEvidence(item,"anatomical_support_fraction",coverage);
                    setEvidence(item,"semantic_source",literalEvidence("rear_crown_attachment"));
                }
                continue;
            }
            if (box[1]>face[3] && !torsoSupport.empty()) {
                const auto body=supportBounds(torsoSupport);
                const double width=body[2]-body[0],height=body[3]-body[1];
                const std::array<double,4> chest{body[0]-.12*width,body[1]-.08*height,
                    body[2]+.12*width,body[1]+.65*height};
                if (fractionInside(cloud,chest)>.94) {
                    double coverage=.5;
                    std::size_t host=materials.size();
                    for (const auto candidate : known) {
                        const auto& surface=materials[candidate];
                        const auto role=atEvidence(surface,"role").as_string().view();
                        if ((role!="bodice" && role!="torso") || surface.sourceObjectRef().if_contains("receiver"))
                            continue;
                        const auto area=observation::ngRigAlphaCoverage(surface,cloud,
                            compat::RetainedString::fromStaticLiteral("alpha_runs_32"),nullptr);
                        // Prefer outer fabric or a drawn chest lobe over the
                        // underlying skin if both support most of the strap.
                        const bool outer=role=="bodice";
                        const bool onFabric=host<materials.size() &&
                            atEvidence(materials[host],"role").as_string().view()=="bodice";
                        if (area>.5 && (outer!=onFabric ? outer : area>coverage)) {
                            host=candidate;
                            coverage=area;
                        }
                    }
                    if (host!=materials.size()) {
                        setEvidence(item,"role",literalEvidence("chest_accessory"));
                        setEvidence(item,"support_part",atEvidence(materials[host],"uuid"));
                        setEvidence(item,"anatomical_support_fraction",coverage);
                        setEvidence(item,"semantic_source",literalEvidence("chest_surface_attachment"));
                        continue;
                    }
                }
            }
        }
        setEvidence(materials[i],"role",atEvidence(materials[support],"role"));setEvidence(materials[i],"support_part",atEvidence(materials[support],"uuid"));
        setEvidence(materials[i],"semantic_source",familyLength ? literalEvidence("garment_family_contact") :
            literalEvidence("alpha_proximal_support_candidate"));
        const auto role=atEvidence(materials[support],"role").as_string();
        if (garmentPanel(role.view()) || role.view()=="chest_accessory" || role.view()=="pelvis_accessory") {
            std::string_view prefix=families[i];
            const auto last=prefix.find_last_of('_');
            if (last==std::string_view::npos) continue;
            // Retain side markers, but allow adjacent numbered sections.
            if (prefix.find_first_not_of("0123456789",last+1)==std::string_view::npos)
                prefix=prefix.substr(0,last);
            if (!prefix.empty() && !cloud.empty()) attachments.push_back({i,prefix,{}});
        } else if (!roots.empty()) unresolved.push_back({i,roots,contact});
    }
    // A hanging detail can start on another detail, beyond the original
    // garment. Freeze the first pass so children cannot support each other.
    for (const auto& [i,roots,contact] : unresolved) {
        ngRigCheckpoint(context);
        const auto& path=families[i];
        std::size_t best=0,selected=0;
        double nearest=INFINITY;
        for (auto& [candidate,prefix,index] : attachments) {
            if (prefix.size()<best || path.size()<=prefix.size() ||
                !path.starts_with(prefix) || path[prefix.size()]!='_') continue;
            if (!index) index=allocateAlphaSupportIndex(ngRigPoints(atEvidence(materials[candidate],"cloud")));
            compat::Slice<double> distances;
            for (const auto p : roots) distances.append(index->distance(p));
            const auto distance=quantile(distances,.5);
            if (distance>contact || (prefix.size()==best && distance>=nearest)) continue;
            best=prefix.size();
            selected=candidate;
            nearest=distance;
        }
        // Keep the original measurement inputs. Bind the artwork to its
        // support after the anatomical scaffold and fitted joints are fixed.
        if (best) setEvidence(materials[i],"garment_support_part",atEvidence(materials[selected],"uuid"));
    }
    // Unmasked prints are paint on a panel. Select the underlying fabric
    // using coverage over the whole print, never just its uppermost pixels.
    const auto print=[](const Json& m) {
        static const std::regex pattern("(^|_)(patterns?|prints?|embroidery|motifs?)(_|$)");
        return std::regex_search(nameTokens(atEvidence(m,"name").as_string()),pattern);
    };
    for (const auto i : known) {
        auto& item=materials[i];
        const auto role=atEvidence(item,"role").as_string().view();
        if (explicitRole[i] || evidenceObject(item).if_contains("receiver")) continue;
        // A trunk label can also describe lacing painted on a bodice.
        // Require the fabric to be behind the fastening and cover it.
        static const std::regex fastening("(^|_)(strings?|ribbons?|laces?|lacing|cords?)([0-9]*)(_|$)");
        const bool fastened=role=="torso" && !item.sourceObjectRef().if_contains("support_part") &&
            std::regex_search(nameTokens(atEvidence(item,"name").as_string()),fastening);
        if (!fastened && (!garmentPanel(role) || !print(item))) continue;
        const auto cloud=ngRigPoints(atEvidence(item,"cloud"));
        if (cloud.empty()) continue;
        double best=fastened ? .9 : .5;
        std::size_t panel=materials.size();
        for (const auto candidate : known) {
            const auto& surface=materials[candidate];
            if (atEvidence(surface,"role").as_string().view()!=(fastened ? "bodice" : role) ||
                    surface.sourceObjectRef().if_contains("receiver") || print(surface)) continue;
            if (fastened && (surface.sourceObjectRef().if_contains("neckline") ||
                    ngRigNumber(atEvidence(item,"source_order"))<=ngRigNumber(atEvidence(surface,"source_order"))))
                continue;
            const auto coverage=observation::ngRigAlphaCoverage(surface,cloud,
                compat::RetainedString::fromStaticLiteral("alpha_runs_32"),nullptr);
            if (coverage>best) { panel=candidate; best=coverage; }
        }
        if (panel==materials.size()) continue;
        setEvidence(item,"support_part",atEvidence(materials[panel],"uuid"));
        setEvidence(item,"anatomical_support_fraction",best);
        if (fastened) {
            setEvidence(item,"role",literalEvidence("bodice"));
            setEvidence(item,"semantic_source",literalEvidence("garment_fastening_support"));
        } else setEvidence(item,"semantic_source",literalEvidence("garment_print_support"));
    }
    for(auto& m:materials)if(!atEvidence(m,"static").as_bool()) {
        phase = "material ownership: " + std::string(atEvidence(m,"path").as_string().view());
        if(atEvidence(m,"role").as_string().view()=="local"){setEvidence(m,"owner",literalEvidence("local"));setEvidence(m,"chart",literalEvidence("local"));continue;}
        for(auto rule:atEvidence(specification,"rules").sourceArrayValue())if(atEvidence(rule,"id").as_string().view()==atEvidence(m,"role").as_string().view()){setEvidence(m,"owner",atEvidence(rule,"owner"));setEvidence(m,"chart",atEvidence(rule,"chart"));break;}
        enforceEvidence(evidenceObject(m).if_contains("owner"),"Unsupported automatic material role",422);
        if (getEvidence(m,"semantic_source",literalEvidence("")).as_string().view()=="rear_torso_attachment")
            setEvidence(m,"chart",literalEvidence("attachment:back"));
        if (getEvidence(m,"semantic_source",literalEvidence("")).as_string().view()=="bilateral_temple_cover")
            setEvidence(m,"chart",literalEvidence("hair:both"));
        if (getEvidence(m,"semantic_source",literalEvidence("")).as_string().view()=="rear_crown_attachment")
            setEvidence(m,"chart",literalEvidence("hair:back"));
        if (atEvidence(m,"feature").as_string().view()=="sclera" &&
                !evidenceObject(m).if_contains("landmark_cloud")) {
            const auto* support=evidenceObject(m).if_contains("alpha_runs_32");
            const auto* dimensions=evidenceObject(m).if_contains("texture_size");
            const auto* mapping=evidenceObject(m).if_contains("source_root_mapping");
            if (!support || !dimensions || !mapping) continue;
            const auto size=dimensions->sourceArrayValue();
            const auto width=ngRigUnsigned(size[0]), height=ngRigUnsigned(size[1]);
            auto runs=support->sourceArrayValue();
            compat::Slice<std::uint8_t> alpha;
            alpha.resize(width*height*4);
            std::size_t area=0;
            for (std::size_t i=0;i<runs.size();i+=2) {
                const auto start=ngRigUnsigned(runs[i]), count=ngRigUnsigned(runs[i+1]);
                for (auto pixel=start;pixel<start+count;++pixel) alpha[pixel*4+3]=255;
                area+=count;
            }
            if (!area) continue;
            auto main=observation::ngRigLargestAlphaComponent(alpha,width,height,context);
            std::size_t mainArea=0;
            for (std::size_t pixel=3;pixel<main.size();pixel+=4) mainArea+=main[pixel]!=0;
            // Ignore detached specks on one eye surface. A shared layer
            // containing two substantial apertures retains both.
            if (mainArea<area && double(mainArea)/area>=.85) {
                auto points=observation::ngRigTextureSupport(main,width,height,*mapping,40000,context);
                setEvidence(m,"landmark_cloud",ngRigPointsJson(points));
            }
        }
    }
    auto result=duplicateEvidence(observation);setEvidence(result,"materials",materials);setEvidence(result,"options",options);return result;
    } catch (const compat::ThrowableException& error) {
        throw compat::ThrowableException(copiedEvidenceMessage(phase + ": " + std::string(error.msg.view())),
            compat::RetainedString::fromStaticLiteral("nijigenerate/autorig/deterministic/evidence_classify.cpp"), 0);
    }
}
}
