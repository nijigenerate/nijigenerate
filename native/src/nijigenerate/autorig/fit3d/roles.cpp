#include "roles.hpp"
#include "../garment_role.hpp"

#include <stdexcept>
#include <tuple>

namespace nijigenerate::autorig::fit3d::detail {
namespace {
struct Layer {
    const NeutralLayer* source;
    std::string label;
    std::string region;
    char side{};
};

std::string labelOf(std::string_view name,char& side) {
    std::vector<std::string> tokens;
    std::string token;
    for (const auto byte : name) {
        const auto c=static_cast<unsigned char>(byte);
        if (c>=128 || (c>='a' && c<='z') || (c>='A' && c<='Z')) {
            const auto lower=c>='A' && c<='Z'?c-'A'+'a':c;
            if ((lower=='l' || lower=='r') && !token.empty() && static_cast<unsigned char>(token.back())>=128) {
                tokens.push_back(std::move(token));
                token.clear();
            }
            token.push_back(static_cast<char>(lower));
        } else if (!token.empty()) {
            tokens.push_back(std::move(token));
            token.clear();
        }
    }
    if (!token.empty()) tokens.push_back(std::move(token));
    std::string label;
    for (const auto& word : tokens) {
        if (word=="left" || word=="l" || word=="左") side='L';
        else if (word=="right" || word=="r" || word=="右") side='R';
        else {
            if (!label.empty()) label+=' ';
            if (word=="feet") label+="foot";
            else if (word=="arms" || word=="legs" || word=="palms" || word=="thumbs" ||
                     word=="fingers" || word=="foots") label.append(word,0,word.size()-1);
            else label+=word;
        }
    }
    return label;
}

bool oneOf(std::string_view item,std::initializer_list<std::string_view> words) {
    return std::find(words.begin(),words.end(),item)!=words.end();
}

std::string_view headWord(std::string_view label) { return label.substr(0,label.find(' ')); }

bool hasWord(std::string_view label,std::string_view word) {
    for (auto offset=label.find(word);offset!=std::string_view::npos;offset=label.find(word,offset+1)) {
        const auto end=offset+word.size();
        if ((!offset || label[offset-1]==' ') && (end==label.size() || label[end]==' ')) return true;
    }
    return false;
}

bool shadow(std::string_view label) { return hasWord(label,"shadow") || label.find("影")!=std::string_view::npos; }

bool rearLabel(std::string_view label) { return hasWord(label,"back") || hasWord(label,"rear"); }

bool armCandidate(std::string_view label) {
    return oneOf(label,{"arm","upper arm","lower arm","arm upper","arm lower","腕","腕上","腕下","上腕",
        "前腕","wrist","handwear"});
}

constexpr std::array digits{"thumb","index finger","middle finger","ring finger","little finger"};
constexpr std::array digitAliases{"親指","人差し指","中指","薬指","小指"};

bool palmCandidate(std::string_view label) {
    return oneOf(label,{"palm","palm line","glove hole","hand","手のひら"});
}

bool digitCandidate(std::string_view label) {
    return label=="thmb" || std::ranges::find(digits,label)!=digits.end() ||
        std::ranges::find(digitAliases,label)!=digitAliases.end();
}

double length(XY p,XYZ a,XYZ b) {
    const auto x=b[0]-a[0],y=b[1]-a[1];
    const auto t=std::clamp(((p[0]-a[0])*x+(p[1]-a[1])*y)/std::max(1.,x*x+y*y),0.,1.);
    return std::hypot(p[0]-a[0]-t*x,p[1]-a[1]-t*y);
}

void registerSides(std::vector<Layer>& parts,const Joints& joints) {
    std::map<std::string,std::vector<double>,std::less<>> scores;
    for (const auto& part : parts) {
        const auto& region=part.region;
        if (!part.side || shadow(part.label) || oneOf(headWord(part.label),{"wing","ribbon"}) ||
            (region!="arm" && region!="leg")) continue;
        const auto& mask=*part.source->mask;
        std::array<std::vector<double>,2> distance;
        const auto sample=resizeAlpha(mask.image,48,48,true);
        for (std::size_t y=0;y<48;++y) for (std::size_t x=0;x<48;++x) if (sample[y*48+x]>=128) {
            const XY p{mask.box[0]+(x+.5)*mask.image.width/48.,mask.box[1]+(y+.5)*mask.image.height/48.};
            for (std::size_t side=0;side<2;++side) {
                const auto end=side?".R":".L";
                const auto& a=joints.at(std::string(region=="arm"?"UpperArm":"Thigh")+end);
                const auto& b=joints.at(std::string(region=="arm"?"Forearm":"Shin")+end);
                const auto& c=joints.at(std::string(region=="arm"?"Hand":"Foot")+end);
                distance[side].push_back(std::min(length(p,a,b),length(p,b,c)));
            }
        }
        if (distance[0].empty()) continue;
        const auto l=median(std::move(distance[0])),r=median(std::move(distance[1]));
        scores[region].push_back((part.side=='L'?l-r:r-l)/std::max(1.,l+r));
    }
    for (const auto& [region,values] : scores) if (values.size()>=2 && median(values)>.25)
        for (auto& part : parts) if (part.side && part.region==region) part.side=part.side=='L'?'R':'L';
}

RestView faceView(std::span<const Layer> parts,const Mask& face) {
    const auto [x,y,r,b]=face.box;
    const auto width=double(r-x),height=double(b-y);
    RestView result{{(x+r)*.5,(y+b)*.5}};
    std::array<std::array<std::vector<XY>,2>,3> pairs;
    std::vector<XY> midline;
    for (const auto& part : parts) {
        const auto& layer=*part.source;
        if (!layer.active || layer.mask.get()==&face || shadow(part.label)) continue;
        if (!layer.category.empty() && layer.category!="face" && layer.region!="head") continue;
        const auto label=part.label;
        const auto kind=oneOf(label,{"eye white","eyewhite","白目"})?0:
            oneOf(label,{"eyebrow","brow","眉","眉毛"})?1:
            oneOf(label,{"eyelash","eyelid","まつげ","まつ毛"})?2:-1;
        const auto nose=oneOf(label,{"nose","鼻"});
        if (kind<0 && !nose) continue;
        const auto p=alphaCenter(*layer.mask);
        if (!face.contains(p)) continue;
        if (nose) midline.push_back(p);
        else if (p[1]>y+height*.2 && p[1]<y+height*.85)
            pairs[kind][p[0]>result.center[0]].push_back(p);
    }
    std::vector<double> angles;
    std::vector<XY> centers;
    for (const auto& pair : pairs) {
        if (pair[0].size()!=1 || pair[1].size()!=1) continue;
        const auto a=pair[0].front(),c=pair[1].front();
        if (c[0]-a[0]<width*.2) continue;
        angles.push_back(std::atan2(c[1]-a[1],c[0]-a[0]));
        centers.push_back({(a[0]+c[0])*.5,(a[1]+c[1])*.5});
    }
    if (angles.empty()) return result;
    const auto roll=median(std::move(angles));
    if (std::abs(roll)>.05) result.roll=roll;
    // De-roll the landmarks before measuring the horizontal displacement.
    // A tilted pair of eyes alone is not evidence of a turned head.
    const auto offset=[&](XY p) {
        return ((p[0]-result.center[0])*std::cos(result.roll)+
            (p[1]-result.center[1])*std::sin(result.roll))/width;
    };
    std::vector<double> distances;
    for (const auto p : centers) distances.push_back(offset(p));
    const auto eyes=median(std::move(distances));
    if (midline.size()==1) {
        const auto nose=offset(midline.front());
        const auto movement=(nose+eyes)*.5;
        if (nose*eyes>=0. && std::abs(movement)>.035)
            result.yaw=std::atan(2.*movement)*ease((std::abs(movement)-.035)/.05);
    }
    return result;
}

bool skinPixel(const std::uint8_t* pixel,XYZ color) {
    return std::hypot(double(pixel[0])-color[0],double(pixel[1])-color[1],double(pixel[2])-color[2])
        <=std::hypot(color[0],color[1],color[2])/5. &&
        double(pixel[0])-pixel[2]>=(double(color[0])-color[2])*.67;
}

bool skin(const Mask& mask,XYZ color) {
    const auto image=resizeBox(mask.image,64,64);
    std::size_t solid=0,supported=0;
    for (std::size_t i=0;i<image.rgba.size();i+=4) if (image.rgba[i+3]>=192) {
        ++solid;
        supported+=skinPixel(image.rgba.data()+i,color);
    }
    return solid && supported>=.72*solid;
}

XYZ referenceSkin(const Mask& face) {
    const auto image=resizeBox(face.image,64,64);
    std::array<std::vector<double>,3> channels;
    for (std::size_t i=0;i<image.rgba.size();i+=4) if (image.rgba[i+3]>=192)
        for (std::size_t axis=0;axis<3;++axis) channels[axis].push_back(image.rgba[i+axis]);
    XYZ result{};
    if (!channels[0].empty()) for (std::size_t i=0;i<3;++i)
        result[i]=median(std::move(channels[i]));
    return result;
}

struct IntegratedHand { MaskPtr palm,sleeve; std::optional<XY> wrist; };
IntegratedHand integratedHand(const Mask& sleeve,XYZ color,const Joints& joints,std::size_t side) {
    constexpr auto resolution=224.;
    const auto ratio=std::min(1.,resolution/std::max(sleeve.image.width,sleeve.image.height));
    const auto width=std::max(1,int(std::nearbyint(sleeve.image.width*ratio)));
    const auto height=std::max(1,int(std::nearbyint(sleeve.image.height*ratio)));
    const auto image=resizeLanczos(sleeve.image,width,height);
    const XY step{double(sleeve.image.width)/width,double(sleeve.image.height)/height};
    const auto root=joints.at(side?"UpperArm.R":"UpperArm.L"),elbow=joints.at(side?"Forearm.R":"Forearm.L");
    const auto neck=joints.at("Neck");
    const auto length=std::hypot(root[0]-elbow[0],root[1]-elbow[1]);
    Bytes field(width*height);
    for (std::size_t i=0;i<field.size();++i)
        field[i]=image.rgba[4*i+3]>=144 && skinPixel(image.rgba.data()+4*i,color);
    double best=0.;
    std::vector<int> region;
    std::vector<XY> points;
    for (int k=0;k<static_cast<int>(field.size());++k) if (field[k]) {
        std::vector<int> component{k};
        field[k]=0;
        std::vector<XY> samples;
        XY center{};
        for (std::size_t i=0;i<component.size();++i) {
            const auto pixel=component[i],x=pixel%width,y=pixel/width;
            const XY sample{sleeve.box[0]+(x+.5)*step[0],sleeve.box[1]+(y+.5)*step[1]};
            samples.push_back(sample);
            center[0]+=sample[0]; center[1]+=sample[1];
            for (const auto offset : {XY{-1,0},XY{1,0},XY{0,-1},XY{0,1}}) {
                const auto a=x+int(offset[0]),b=y+int(offset[1]),index=b*width+a;
                if (a>=0 && b>=0 && a<width && b<height && field[index]) {
                    field[index]=0;
                    component.push_back(index);
                }
            }
        }
        if (samples.size()<8) continue;
        for (auto& x : center) x/=samples.size();
        const auto score=samples.size()*std::max((side?-1.:1.)*(center[0]-neck[0]),0.);
        if (score>best && std::hypot(center[0]-root[0],center[1]-root[1])>.3*length) {
            best=score;
            region=std::move(component);
            points=std::move(samples);
        }
    }
    if (region.empty()) return {};
    Bytes extent(width*height);
    for (const auto pixel : region)
        for (int y=std::max(0,pixel/width-1);y<=std::min(height-1,pixel/width+1);++y)
            for (int x=std::max(0,pixel%width-1);x<=std::min(width-1,pixel%width+1);++x)
                extent[y*width+x]=1;
    auto hand=sleeve,remainder=sleeve;
    for (std::size_t y=0;y<sleeve.image.height;++y) for (std::size_t x=0;x<sleeve.image.width;++x) {
        const auto index=int((y+.5)/step[1])*width+int((x+.5)/step[0]);
        auto& output=extent[index]?remainder:hand;
        output.image.rgba[(y*sleeve.image.width+x)*4+3]=0;
    }
    std::vector<double> distances;
    for (const auto p : points) distances.push_back(std::hypot(p[0]-elbow[0],p[1]-elbow[1]));
    const auto cutoff=quantile(distances,.2);
    std::array<std::vector<double>,2> nearest;
    for (std::size_t i=0;i<points.size();++i) if (distances[i]<=cutoff)
        for (std::size_t axis=0;axis<2;++axis) nearest[axis].push_back(points[i][axis]);
    return {trimMask(hand,hand.box),trimMask(remainder,remainder.box),
        XY{median(nearest[0]),median(nearest[1])}};
}

MaskPtr chestRegion(MaskPtr mask,const Joints& joints) {
    if (!mask) return {};
    const auto [x,y,z]=joints.at("Chest");
    const auto a=joints.at("UpperArm.L"),b=joints.at("UpperArm.R");
    const auto span=std::hypot(a[0]-b[0],a[1]-b[1]);
    auto top=std::max((a[1]+b[1])*.5,y-span*.44),bottom=std::min(joints.at("Spine")[1],y+span*.40);
    if (bottom<=top) { top=y-span*.35; bottom=y+span*.35; }
    return trimMask(*mask,{int(std::nearbyint(x-span*.62)),int(std::nearbyint(top)),
        int(std::nearbyint(x+span*.62)),int(std::nearbyint(bottom))});
}

MaskPtr splitWithBones(const Mask& mask,const Joints& joints,std::size_t side) {
    std::array<std::array<double,3>,2> levels{},axes{};
    for (std::size_t s=0;s<2;++s) for (std::size_t k=0;k<3;++k) {
        const auto name=std::array{"Thigh","Shin","Foot"}[k];
        const auto point=joints.at(std::string(name)+(s?".R":".L"));
        axes[s][k]=point[0];
        levels[s][k]=point[1];
    }
    auto cut=mask;
    for (std::size_t r=0;r<cut.image.height;++r) {
        const auto y=double(cut.box[1])+r;
        const auto a=interpolate(y,levels[side],axes[side]);
        const auto b=interpolate(y,levels[1-side],axes[1-side]);
        const auto middle=(a+b)*.5;
        for (std::size_t c=0;c<cut.image.width;++c)
            if ((double(cut.box[0])+c<middle)!=(a<b)) cut.image.rgba[(r*cut.image.width+c)*4+3]=0;
    }
    return trimMask(cut,cut.box);
}

MaskPtr inferPalm(MaskPtr mask,XYZ elbow,XYZ wrist) {
    if (!mask) return {};
    const auto length=std::hypot(wrist[0]-elbow[0],wrist[1]-elbow[1]);
    if (length<=0.) return {};
    const XY axis{(wrist[0]-elbow[0])/length,(wrist[1]-elbow[1])/length};
    const auto distance=[&](std::size_t x,std::size_t y) {
        return (double(mask->box[0])+x-wrist[0])*axis[0]+(double(mask->box[1])+y-wrist[1])*axis[1];
    };
    std::vector<double> painted;
    for (std::size_t y=0;y<mask->image.height;++y) for (std::size_t x=0;x<mask->image.width;++x)
        if (mask->image.rgba[(y*mask->image.width+x)*4+3]>=96) painted.push_back(distance(x,y));
    if (painted.empty()) return {};
    const auto limit=std::min(-length*.13,quantile(std::move(painted),.72));
    auto distal=*mask;
    for (std::size_t y=0;y<mask->image.height;++y) for (std::size_t x=0;x<mask->image.width;++x)
        if (distance(x,y)<limit) distal.image.rgba[(y*mask->image.width+x)*4+3]=0;
    return trimMask(distal,distal.box);
}
}

MaskPtr trimMask(const Mask& mask,std::array<int,4> bounds) {
    bounds={std::max(bounds[0],mask.box[0]),std::max(bounds[1],mask.box[1]),
        std::min(bounds[2],mask.box[2]),std::min(bounds[3],mask.box[3])};
    if (bounds[2]<=bounds[0] || bounds[3]<=bounds[1]) return {};
    auto result=crop(mask,bounds);
    std::array visible{int(result->image.width),int(result->image.height),0,0};
    for (int y=0;y<static_cast<int>(result->image.height);++y)
        for (int x=0;x<static_cast<int>(result->image.width);++x)
            if (result->image.rgba[(y*result->image.width+x)*4+3]>=32) {
                visible[0]=std::min(visible[0],x); visible[1]=std::min(visible[1],y);
                visible[2]=std::max(visible[2],x+1); visible[3]=std::max(visible[3],y+1);
            }
    if (visible[2]<=visible[0] || visible[3]<=visible[1]) return {};
    if (visible==std::array{0,0,int(result->image.width),int(result->image.height)}) return result;
    return crop(*result,{bounds[0]+visible[0],bounds[1]+visible[1],bounds[0]+visible[2],bounds[1]+visible[3]});
}

MaskPtr mergeMasks(std::span<const MaskPtr> masks) {
    const auto first=std::find_if(masks.begin(),masks.end(),[](const auto& mask){return bool(mask);});
    if (first==masks.end()) return {};
    if (std::none_of(first+1,masks.end(),[](const auto& mask){return bool(mask);})) return *first;
    auto box=(*first)->box;
    for (const auto& mask : masks) if (mask) {
        for (std::size_t k=0;k<2;++k) {
            box[k]=std::min(box[k],mask->box[k]);
            box[k+2]=std::max(box[k+2],mask->box[k+2]);
        }
    }
    auto image=solidImage(box[2]-box[0],box[3]-box[1],{0,0,0,0});
    std::vector<std::string> names;
    for (const auto& mask : masks) if (mask) {
        composite(image,mask->image,mask->box[0]-box[0],mask->box[1]-box[1]);
        for (const auto& name : mask->names)
            if (std::find(names.begin(),names.end(),name)==names.end()) names.push_back(name);
    }
    return std::make_shared<Mask>(Mask{std::move(image),box,std::move(names)});
}

MaskPtr compositeColor(const NeutralModel& model,MaskPtr mask,std::span<const MaskPtr> excluded) {
    if (!mask) return {};
    Image result;
    if (model.composite.width) result=crop(model.composite,mask->box);
    else {
        std::vector<const NeutralLayer*> drawn;
        for (const auto& layer : model.layers) if (layer.active) drawn.push_back(&layer);
        std::stable_sort(drawn.begin(),drawn.end(),[](const auto* a,const auto* b) {return a->order>b->order;});
        result=solidImage(mask->image.width,mask->image.height,{0,0,0,255});
        for (const auto* part : drawn) {
            const auto& layer=*part->mask;
            const std::array box{std::max(mask->box[0],layer.box[0]),std::max(mask->box[1],layer.box[1]),
                std::min(mask->box[2],layer.box[2]),std::min(mask->box[3],layer.box[3])};
            if (box[0]>=box[2] || box[1]>=box[3]) continue;
            const auto section=crop(layer,box);
            composite(result,section->image,box[0]-mask->box[0],box[1]-mask->box[1]);
        }
    }
    bool visible=false;
    for (std::size_t y=0;y<result.height;++y) for (std::size_t x=0;x<result.width;++x) {
        const auto index=(y*result.width+x)*4+3;
        const XY p{double(mask->box[0])+x,double(mask->box[1])+y};
        const auto hidden=mask->image.rgba[index]>=32 &&
            std::any_of(excluded.begin(),excluded.end(),[&](const auto& item){return item && item->contains(p);});
        result.rgba[index]=hidden?0:mask->image.rgba[index];
        visible=visible || result.rgba[index]!=0;
    }
    return visible?std::make_shared<Mask>(Mask{std::move(result),mask->box,mask->names}):mask;
}

FittingRoles resolveRoles(const Template&,const NeutralModel& model) {
    const auto& j=model.joints;
    const auto& chest=j.at("Chest");
    const auto pelvisY=j.at("Pelvis")[1];
    const auto& head=j.at("Head");
    FittingRoles result;
    std::vector<Layer> parts;
    for (const auto& source : model.layers) {
        auto side=source.side;
        auto label=labelOf(artworkKey(source.mask->names.front()),side);
        auto region=source.region;
        if (garment::jacketPanel(label,' ')) region="torso";
        else if (oneOf(headWord(label),{"leg","legwear","脚"}) ||
            oneOf(label,{"upper leg","lower leg"})) region="leg";
        else if ((armCandidate(label) && label!="handwear" && label!="wrist") ||
            palmCandidate(label) || digitCandidate(label)) region="arm";
        parts.push_back({&source,std::move(label),std::move(region),side});
    }
    registerSides(parts,j);
    const auto namedTorso=[](const Layer& entry) {
        const auto& region=entry.region;
        return oneOf(entry.label,{"body","torso","胴","胴体"}) && (region=="torso" || region.empty());
    };
    const auto hasNamedTorso=std::any_of(parts.begin(),parts.end(),namedTorso);
    const NeutralLayer* torsoLayer=nullptr;
    std::tuple<bool,bool,bool,double,std::size_t> faceRank{};
    std::tuple<int,double> torsoRank{};
    for (const auto& entry : parts) {
        const auto& layer=*entry.source;
        const auto& label=entry.label;
        const auto shade=shadow(label),back=rearLabel(label);
        const auto& [x,y,r,b]=layer.mask->box;
        const auto area=(r-x)*double(b-y);
        const auto namedFace=oneOf(label,{"face","face base","顔","顔面"});
        if (namedFace || (layer.category=="face" && !shade)) {
            const auto rank=std::tuple(namedFace, x<=head[0] && head[0]<=r, y<=head[1] && head[1]<=b,
                area, std::string::npos-layer.mask->names.front().size());
            if (!result.face || rank>faceRank) { result.face=layer.mask; faceRank=rank; }
        }
        const auto body=hasNamedTorso ? namedTorso(entry) : layer.category=="body" && !shade;
        const auto central=x<=chest[0] && chest[0]<=r && y<=chest[1] && chest[1]<b;
        const auto front=central && layer.category=="topwear_front" && !shade && !back &&
            !garment::jacketPanel(label,' ');
        const auto tier=body ? (central?3:1) : front ? 2 : 0;
        const auto rank=std::tuple(tier,area);
        if (tier && rank>torsoRank) { torsoLayer=&layer; torsoRank=rank; }
    }
    if (!result.face) throw std::invalid_argument("Cannot identify the INX face layer");
    result.faceView=faceView(parts,*result.face);
    if (!torsoLayer) throw std::invalid_argument("Cannot identify the INX torso layer");
    result.torso=torsoLayer->mask;
    const auto color=referenceSkin(*result.face);
    std::vector<MaskPtr> primary,chestParts,anatomical,hems,skirts,rear,dress,waist,waistMarker,wrapBelt,rearBelt,neck,neckBands,sharedLeg,
        shirt,corset,chestTrim,explicitFront,frills,pelvis;
    std::array<std::vector<MaskPtr>,2> bust,highlight,leg,legAnatomy,arm,armArt,sleeve,hand,foot,handwear,
        armAlternatives,inferredArms,inferredHands;
    std::vector<MaskPtr> sharedLegAnatomy,sharedFoot;
    std::array<std::array<std::vector<MaskPtr>,5>,2> fingers;
    std::array<bool,2> authoredSleeve{},glove{};
    std::map<std::string,std::vector<MaskPtr>,std::less<>> panels;
    for (const auto& entry : parts) {
        const auto& layer=*entry.source;
        const auto& mask=layer.mask;
        const auto& label=entry.label;
        const auto& role=layer.category;
        const auto s=entry.side=='R'?1:0;
        const auto [x,y,r,b]=mask->box;
        const auto back=rearLabel(label),shade=shadow(label);
        const auto word=headWord(label);
        const auto jacketPanel=garment::jacketPanel(label,' ');
        const bool jacketTie=(label.starts_with("jacket") || label.starts_with("hood")) &&
            (label.find("string")!=std::string::npos || label.find("tie")!=std::string::npos);
        const auto hoodShell=word=="hood" && !hasWord(label,"string") &&
            !hasWord(label,"tie") && !hasWord(label,"cord") &&
            !hasWord(label,"sleeve") && !hasWord(label,"cuff");
        const bool breast=oneOf(label,{"breast","breasts","boob","chest","胸"});
        const auto localized=breast || role.starts_with("chest_volume") || label=="bodice";
        if (layer.active && !shade && !back && (localized || (entry.region=="torso" && role=="body")))
            result.chestContours.push_back({mask,localized});
        if (breast) {
            primary.push_back(mask);
            chestParts.push_back(mask);
            if (skin(*mask,color)) {
                anatomical.push_back(mask);
                if (entry.side) bust[s].push_back(mask);
            }
        } else if (label.starts_with("bodice") || label.starts_with("breast ") || label.starts_with("breasts ") ||
            label.starts_with("boob ") || label.starts_with("胸 ")) {
            chestParts.push_back(mask);
            if (oneOf(label,{"breast highlight","breasts highlight","boob highlight","胸 ハイライト"}) && entry.side)
                highlight[s].push_back(mask);
        }
        if (oneOf(label,{"neck","neck shadow","首","首影","neck band"})) neck.push_back(mask);
        if (label=="neck band" || (back && label.starts_with("neck band "))) neckBands.push_back(mask);
        if (label.starts_with("corset")) corset.push_back(mask);
        const auto ribbon=label=="ribbon" || label.starts_with("ribbon ");
        const auto waistRibbon=ribbon && y>chest[1] && b>j.at("Spine")[1] && b-y>=(r-x)*.4;
        if (waistRibbon) panels["Waist ribbon"].push_back(mask);
        if (label=="collar" || label.starts_with("collar ") || label=="襟" || label.starts_with("襟 ") ||
            label.starts_with("neck ring") || (ribbon && !waistRibbon))
            chestTrim.push_back(mask);
        if (label=="topwear front") explicitFront.push_back(mask);
        const auto scalp=oneOf(label,{"back head","back of head","head back","occiput","hair scalp","scalp","後頭部"});
        if (scalp && layer.active) result.scalp=mask;
        const bool topwear=(role=="topwear_front" && !back) || oneOf(label,{"topwear back","vest"});
        const auto leftShoulder=j.at("UpperArm.L")[0],rightShoulder=j.at("UpperArm.R")[0];
        if (role=="neckline" && !back && !shade && x<=std::min(leftShoulder,rightShoulder) &&
                r>=std::max(leftShoulder,rightShoulder) &&
                std::find(chestTrim.begin(),chestTrim.end(),mask)==chestTrim.end())
            chestTrim.push_back(mask);
        if (topwear && !shade && !breast && !hoodShell && !jacketPanel && !jacketTie && !label.starts_with("dress skirt") &&
            !label.starts_with("ribbon") && label.find("highlight")==std::string::npos &&
            label.find("pattern")==std::string::npos && !label.starts_with("hood") && !label.starts_with("collar"))
        {
            shirt.push_back(mask);
            if (!back && layer.active && role=="topwear_front" && !localized)
                result.chestContours.push_back({mask,false});
            if (label=="topwear back") result.integratedApron.push_back(mask);
        }
        if (oneOf(label,{"skirt","スカート","bottomwear front"}) || (label.starts_with("dress skirt") && !back)) {
            hems.push_back(mask);
            skirts.push_back(mask);
            if (label.starts_with("dress skirt") && y<=chest[1] && chest[1]<pelvisY && pelvisY<b)
                dress.push_back(mask);
        } else if (oneOf(label,{"skirt shadow","skirt belt","スカートベルト","apron"})) {
            skirts.push_back(mask);
            if (shade) result.compositeSkirt=true;
        }
        if (label.starts_with("dress ") && label.find("pattern")!=std::string::npos) {
            result.compositeDress=true;
            result.compositeSkirt=true;
        }
        if (oneOf(label,{"train back","back train","bottomwear back"}) ||
            (label.find("skirt")!=std::string::npos && (back || role.starts_with("skirt_back")))) rear.push_back(mask);
        if (label.find("帯下")!=std::string::npos) waistMarker.push_back(mask);
        else if (role=="topwear_waist" && !back &&
            (label=="belt" || label.starts_with("belt ") || label=="腰帯" || label.starts_with("腰帯 ")) &&
            r-x>=2*(b-y)) waist.push_back(mask);
        if (role=="topwear_waist" && (label=="belt" || label.starts_with("belt ") ||
                label=="腰帯" || label.starts_with("腰帯 ")))
            (back ? rearBelt : wrapBelt).push_back(mask);
        if (oneOf(label,{"pants","shorts","trousers"})) result.hipCover=mask;
        const auto anatomicalLeg=oneOf(label,{"leg","legwear","leg base","upper leg","lower leg","leg upper",
            "leg lower","脚","脚上","脚下","脚 ベース"});
        if (anatomicalLeg || oneOf(label,{"leg line","脚上影","脚 ニーソ","脚 輪郭"}) ||
            (entry.region=="leg" && (hasWord(label,"sock") || hasWord(label,"socks") || hasWord(label,"stocking") ||
                hasWord(label,"stockings") || hasWord(label,"highlight") || hasWord(label,"ソックス")))) {
            (entry.side?leg[s]:sharedLeg).push_back(mask);
            if (anatomicalLeg) (entry.side?legAnatomy[s]:sharedLegAnatomy).push_back(mask);
        }
        const auto explicitSleeve=oneOf(word,{"sleeve","sleeves","cuff","cuffs","handwear"}) ||
            word.starts_with("袖") ||
            (role=="sleeve" && !hoodShell && !jacketPanel && !palmCandidate(label) && !digitCandidate(label));
        if (oneOf(word,{"boot","boots","foot","shoe","shoes","footwear","足","靴"}) ||
            (!shade && (word.starts_with("ブーツ") || (entry.region=="leg" &&
                (hasWord(label,"ブーツ") || hasWord(label,"靴")))))) (entry.side?foot[s]:sharedFoot).push_back(mask);
        if (entry.side) {
            if (explicitSleeve) {
                sleeve[s].push_back(mask);
                authoredSleeve[s]=true;
            }
            if (armCandidate(label)) {
                if (label!="handwear" && (role=="skin" || skin(*mask,color))) {
                    arm[s].push_back(mask);
                    armArt[s].push_back(mask);
                } else {
                    if (!explicitSleeve) sleeve[s].push_back(mask);
                    if (oneOf(label,{"arm","腕"})) armAlternatives[s].push_back(mask);
                    else armArt[s].push_back(mask);
                    if (label=="handwear") handwear[s].push_back(mask);
                }
            }
            const std::string suffix=s?".R":".L";
            if (!shade && (oneOf(word,{"arm","handwear","腕","腕l","腕r"}) ||
                (entry.region=="arm" && role=="skin" && b>j.at("UpperArm"+suffix)[1] &&
                y<j.at("Hand"+suffix)[1] && !hasWord(label,"wing") && !hasWord(label,"hand") && !hasWord(label,"finger"))))
                inferredArms[s].push_back(mask);
            if (!shade && (oneOf(word,{"hand","handwear","手のひら"}) || hasWord(label,"glove")))
                inferredHands[s].push_back(mask);
            if (palmCandidate(label)) {
                hand[s].push_back(mask);
                glove[s]|=hasWord(label,"glove");
            }
            for (std::size_t finger=0;finger<digits.size();++finger)
                if (label==digits[finger] || label==digitAliases[finger] || (finger==0 && label=="thmb"))
                    fingers[s][finger].push_back(mask);
        }
        if (!layer.active || shade || explicitSleeve || mask==result.face ||
            (scalp && role!="hair:front")) continue;
        const auto headSide=(x+r)*.5>head[0]?'L':'R';
        const auto hipSide=(x+r)*.5>j.at("Pelvis")[0]?'L':'R';
        const auto smallEar=label=="human ear" || (label.starts_with("ears") && entry.side);
        const auto ear=smallEar || label.starts_with("animal ear") || oneOf(label,{"ear","耳","内耳"}) ||
            (role.starts_with("ear:") && (label=="ear" || label.starts_with("ear ") || label.ends_with(" ear")));
        if (ear) {
            const auto& box=result.face->box;
            const auto isLateral=y>=box[1] && b>(box[1]+box[3])*.5 && b-y<result.face->image.height*.5;
            const auto kind=isLateral || smallEar?"Human ear.":"Animal ear.";
            if (!entry.side && x<head[0] && head[0]<r && r-x>result.face->image.width*.55) {
                const auto center=static_cast<int>(std::nearbyint(head[0]));
                if (auto left=trimMask(*mask,{center,y,r,b})) panels[std::string(kind)+'L'].push_back(left);
                if (auto right=trimMask(*mask,{x,y,center,b})) panels[std::string(kind)+'R'].push_back(right);
            } else panels[std::string(kind)+headSide].push_back(mask);
        } else if (oneOf(label,{"hair side","hair curl"}) && role.starts_with("hair:"))
            panels["Rear side locks"].push_back(mask);
        else if (oneOf(label,{"back hair","back side hair","hair back","hair ear back","後ろ髪","後髪"}) ||
            label.find("ponytail")!=std::string::npos)
            panels["Back hair volume"].push_back(mask);
        else if (scalp)
            panels["Fringe and side locks"].push_back(mask);
        else if (oneOf(label,{"side hair","front hair","hair cheek","hair fringe","hair fringe center","前髪","横髪","ahoge"}) ||
            label.starts_with("bang") || label.starts_with("front bang") || label.starts_with("center bang") ||
            (label.starts_with("hair ") && role=="hair:front"))
            panels["Fringe and side locks"].push_back(mask);
        else if (role=="headwear" || label.starts_with("goggle") || label.starts_with("headband"))
            panels["Head accessories"].push_back(mask);
        // Specific clothing evidence takes precedence over an inferred trailing appendage.
        else if (jacketTie)
            panels[back?"Jacket ties back":"Jacket ties"].push_back(mask);
        else if (label.starts_with("tail") || label.starts_with("尻尾") || role=="tail")
            panels["Tail fitted volume"].push_back(mask);
        else if (label.starts_with("hood")) panels[back?"Hood back":"Hood front"].push_back(mask);
        else if (jacketPanel) {
            const auto panel=entry.side ? std::string("Jacket side.")+entry.side : std::string("Jacket body");
            panels[panel+(back ? " rear" : "")].push_back(mask);
        }
        else if (label.starts_with("jacket") && entry.side)
            panels[std::string("Jacket side.")+entry.side].push_back(mask);
        else if (label.starts_with("skirt frill") || label.starts_with("frill") || label.starts_with("ruffle") ||
            label.starts_with("フリル"))
            frills.push_back(mask);
        else if (oneOf(label,{"skirt panel","skirt cord","スカート紐"}))
            panels[std::string("Skirt side ornament.")+(entry.side?entry.side:hipSide)].push_back(mask);
        else if (oneOf(label,{"side skirt","train side","side train","train","ドレス裾"}) || label.starts_with("under skirt"))
            panels[std::string("Side skirt panel and train.")+hipSide].push_back(mask);
        else if (entry.side && ((label.find("leg")!=std::string::npos && label.find("deco")!=std::string::npos) ||
            (layer.region=="leg" && label.starts_with("ribbon"))))
            panels[std::string("Leg ribbon.")+entry.side+(back?" rear":"")].push_back(mask);
        else if (label.starts_with("wing") && entry.side)
            panels[std::string("Wing.")+entry.side].push_back(mask);
        else if (entry.region=="torso" && oneOf(label,{"lower hip","pelvis","骨盤"})) pelvis.push_back(mask);
        else if (role.starts_with("attachment:pelvis")) panels["Waist accessories"].push_back(mask);
    }
    result.neckTrim=mergeMasks(neckBands);
    // A close-fitting bodice can be drawn without a separate corset layer.
    // Require a continuous covering on both flanks between bust and waist,
    // and a waist seam or fastenings supported by the fabric.
    if (corset.empty() && torsoLayer->category=="body" && skin(*result.torso,color)) {
        const auto shoulderY=(j.at("UpperArm.L")[1]+j.at("UpperArm.R")[1])*.5;
        const auto waistY=j.at("Spine")[1];
        const auto length=waistY-chest[1];
        for (const auto& panel : shirt) {
            const auto [x,y,r,b]=panel->box;
            if (length<=0. || y<=shoulderY || y>=chest[1]+.25*length ||
                    b<waistY-.25*length || b>pelvisY || x>=chest[0] || r<=chest[0]) continue;
            unsigned covered=0,continuous=0;
            for (int row=1;row<=9;++row) {
                const auto station=chest[1]+length*row/10.;
                const auto& body=*result.torso;
                int lo=body.box[0],hi=body.box[2]-1;
                while (lo<hi && !body.contains({double(lo),station})) ++lo;
                while (lo<hi && !body.contains({double(hi),station})) --hi;
                if (hi<=lo) { continuous=0; continue; }
                int painted=0;
                bool flanks=true;
                for (int i=0;i<20;++i) {
                    const auto hit=panel->contains({lo+(hi-lo)*(i+.5)/20.,station});
                    painted+=hit;
                    if (i==0 || i==19) flanks&=hit;
                }
                continuous=flanks && painted>=19 ? continuous+1 : 0;
                covered=std::max(covered,continuous);
            }
            if (covered<7) continue;
            bool attached=false;
            for (const auto& item : parts) {
                const auto& detail=*item.source->mask;
                const auto [l,t,h,d]=detail.box;
                if (!item.source->active || t>=b || d<=y || l>=r || h<=x) continue;
                const bool belt=item.source->category=="topwear_waist" && d>=waistY-.25*length && t<=waistY;
                const bool fastening=item.source->category=="topwear_front" && l>x && h<r && t>=y && d<=b &&
                    (hasWord(item.label,"string") || hasWord(item.label,"lacing") || hasWord(item.label,"lace"));
                if (!belt && !fastening) continue;
                for (int v=std::max(t,y);v<std::min(d,b) && !attached;++v)
                    for (int u=std::max(l,x);u<std::min(h,r);++u) {
                        const XY p{double(u),double(v)};
                        if (detail.contains(p) && panel->contains(p)) { attached=true; break; }
                    }
                if (attached) break;
            }
            if (attached) corset.push_back(panel);
        }
        if (corset.size()==1) {
            result.fittedBodice=true;
            std::erase(shirt,corset.front());
        } else corset.clear();
    }
    result.corset=mergeMasks(corset);
    auto torso=result.torso;
    if (torsoLayer->category!="topwear_front" && skin(*torso,color)) result.trunk.torso=torso;
    else {
        const auto shoulderY=(j.at("UpperArm.L")[1]+j.at("UpperArm.R")[1])*.5;
        if (torso->box[1]>shoulderY) {
            std::vector<MaskPtr> reference{torso};
            reference.insert(reference.end(),chestParts.begin(),chestParts.end());
            reference.insert(reference.end(),waistMarker.begin(),waistMarker.end());
            result.torso=mergeMasks(reference);
        }
        if (std::find(shirt.begin(),shirt.end(),torso)==shirt.end()) shirt.push_back(torso);
    }
    if (std::all_of(neck.begin(),neck.end(),[](const auto& item) {return shadow(artworkKey(item->names.front()));}))
        neck.clear();
    result.neck=mergeMasks(neck);
    if (result.neckTrim) {
        std::erase(neck,result.neckTrim);
        result.neckAnatomy=mergeMasks(neck);
    }
    if (!result.neck) result.neck=result.torso;
    result.trunk.skin=result.face;
    result.trunk.cover=shirt;
    if (result.corset) result.trunk.cover.push_back(result.corset);
    result.topwear=mergeMasks(shirt);
    if (result.compositeDress) result.topwear=compositeColor(model,result.topwear);
    result.chestPrimary=!primary.empty();
    result.chest=mergeMasks(primary);
    if (!result.chest) result.chest=mergeMasks(chestParts);
    if (!result.chest) result.chest=chestRegion(explicitFront.empty()?result.topwear:mergeMasks(explicitFront),j);
    if (!result.chest) result.chest=chestRegion(torso,j);
    if (!result.chest) result.chest=torso;
    result.chestAnatomy=mergeMasks(anatomical);
    std::erase_if(chestParts,[&](const auto& mask) {
        return std::find(anatomical.begin(),anatomical.end(),mask)!=anatomical.end();
    });
    result.chestOuter=mergeMasks(chestParts);
    result.chestTrim=mergeMasks(chestTrim);
    result.hem=mergeMasks(hems);
    result.skirt=mergeMasks(skirts);
    result.rearSkirt=mergeMasks(rear);
    if (!dress.empty()) {
        auto panels=hems;
        if (result.chestOuter) panels.push_back(result.chestOuter);
        result.dress=mergeMasks(panels);
        if (result.compositeDress) result.dress=compositeColor(model,result.dress);
    }
    if (result.hem && result.hem->box[1]<chest[1]) {
        auto box=result.hem->box;
        box[1]=static_cast<int>(std::nearbyint(j.at("Spine")[1]));
        result.hem=trimMask(*result.hem,box);
        result.skirt=result.hem;
    }
    result.trunk.skirt=result.hem?result.hem:result.skirt;
    const auto wrap=result.hem && skirtKind(*result.hem).first=="drape";
    if (wrap && !wrapBelt.empty()) {
        skirts.insert(skirts.end(),wrapBelt.begin(),wrapBelt.end());
        result.skirt=mergeMasks(skirts);
    }
    if (result.compositeSkirt) {
        result.hem=compositeColor(model,result.hem);
        result.skirt=compositeColor(model,result.skirt);
    }
    if (result.hem && !wrap) {
        result.waistband=mergeMasks(waist.empty() ? waistMarker : waist);
        result.trunk.waistband=result.waistband;
        std::erase_if(wrapBelt,[&](const auto& panel) {
            return std::ranges::find(waist,panel)!=waist.end();
        });
        result.skirtStrap=mergeMasks(wrapBelt);
    }
    if (result.hem) result.rearSkirtStrap=mergeMasks(rearBelt);
    const auto combinedLeg=mergeMasks(sharedLeg),combinedLegAnatomy=mergeMasks(sharedLegAnatomy);
    const auto combinedFoot=mergeMasks(sharedFoot);
    for (std::size_t s=0;s<2;++s) {
        const std::string suffix=s?".R":".L";
        const auto shoulder=j.at("UpperArm"+suffix);
        if (authoredSleeve[s]) armArt[s].insert(armArt[s].end(),armAlternatives[s].begin(),armAlternatives[s].end());
        else if (!armAlternatives[s].empty()) {
            const auto distance=[&](const MaskPtr& mask) {
                const auto [left,top,right,bottom]=mask->box;
                return std::hypot(std::max({0.,left-shoulder[0],shoulder[0]-right}),
                    std::max({0.,top-shoulder[1],shoulder[1]-bottom}));
            };
            const auto selected=*std::min_element(armAlternatives[s].begin(),armAlternatives[s].end(),
                [&](const auto& l,const auto& r){return distance(l)<distance(r);});
            if (arm[s].empty() || selected->box[1]<=shoulder[1]) armArt[s].push_back(selected);
        }
        if (armArt[s].empty()) armArt[s]=inferredArms[s];
        result.bust[s]=mergeMasks(bust[s]);
        result.highlights[s]=mergeMasks(highlight[s]);
        result.arms[s]=mergeMasks(arm[s]);
        result.armArt[s]=mergeMasks(armArt[s]);
        result.sleeves[s]=mergeMasks(sleeve[s]);
        result.hands[s]=mergeMasks(hand[s]);
        result.feet[s]=mergeMasks(foot[s]);
        if (!result.hands[s]) if (const auto combined=mergeMasks(handwear[s])) {
            auto distal=integratedHand(*combined,color,j,s);
            if (distal.palm) {
                result.hands[s]=std::move(distal.palm);
                result.sleeves[s]=std::move(distal.sleeve);
                result.handAnchors[s]=distal.wrist;
            }
        }
        if (!result.hands[s]) {
            auto input=mergeMasks(inferredHands[s]);
            if (!input) input=result.armArt[s]?result.armArt[s]:result.sleeves[s];
            result.hands[s]=inferPalm(input,
                j.at("Forearm"+suffix),j.at("Hand"+suffix));
        }
        for (std::size_t k=0;k<fingers[s].size();++k) result.fingers[s][k]=mergeMasks(fingers[s][k]);
        auto drawnLeg=mergeMasks(leg[s]);
        if (!drawnLeg && combinedLeg) drawnLeg=splitWithBones(*combinedLeg,j,s);
        result.legArt[s]=drawnLeg;
        auto anatomy=mergeMasks(legAnatomy[s]);
        if (!anatomy && combinedLegAnatomy) anatomy=splitWithBones(*combinedLegAnatomy,j,s);
        result.trunk.legs[s]={anatomy?anatomy:drawnLeg,anatomy?legAnatomy[s]:leg[s]};
        if (result.trunk.legs[s].mask && result.trunk.legs[s].layers.empty())
            result.trunk.legs[s].layers.push_back(result.trunk.legs[s].mask);
        if (!result.feet[s] && (combinedFoot || drawnLeg)) {
            const auto source=combinedFoot?splitWithBones(*combinedFoot,j,s):drawnLeg;
            if (source) {
                auto box=source->box;
                const auto ankle=j.at("Foot"+suffix)[1],knee=j.at("Shin"+suffix)[1];
                box[1]=static_cast<int>(std::nearbyint(std::max({double(box[1]),ankle-.25*(ankle-knee),
                    box[3]-1.16*source->image.width})));
                result.feet[s]=trimMask(*source,box);
            }
        }
        if (const auto& placed=result.feet[s]; placed && !placed->names.empty()) {
            result.bareFoot[s]=std::ranges::all_of(placed->names,[](const std::string& name) {
                char side{};
                return oneOf(labelOf(artworkKey(name),side),{"foot","足"});
            });
        }
        // Only assess whole painted limb regions. Cropped fingers and
        // individual shadows are too small to classify by skin coverage.
        for (const auto& painted : {result.armArt[s],result.legArt[s],result.feet[s]})
            if (painted && !skin(*painted,color)) result.integratedClothing.push_back(painted);
        if (glove[s] && result.hands[s]) result.integratedClothing.push_back(result.hands[s]);
        result.trunk.shoulders[s]={result.arms[s],result.sleeves[s]};
        result.compositeSleeve[s]=!authoredSleeve[s] && bool(result.sleeves[s]);
    }
    if (const auto& mask=result.chestAnatomy; mask && !result.bust[0] && !result.bust[1]) {
        const auto split=static_cast<int>(std::nearbyint(chest[0]))-mask->box[0];
        if (0<split && split<static_cast<int>(mask->image.width)) {
            std::size_t paired=0,separated=0;
            for (std::size_t y=0;y<mask->image.height;++y) {
                bool left=false,right=false;
                const auto alpha=[&](std::size_t x){return mask->image.rgba[(y*mask->image.width+x)*4+3];};
                for (std::size_t x=0;x<mask->image.width;++x) if (alpha(x)>=96) {
                    if (x<static_cast<std::size_t>(split)) left=true; else right=true;
                }
                if (left && right) {
                    ++paired;
                    if (alpha(split-1)<96 && alpha(split)<96) ++separated;
                }
            }
            if (paired && 2*separated>=paired) {
                const auto [x,y,r,b]=mask->box;
                result.bust={trimMask(*mask,{x+split,y,r,b}),trimMask(*mask,{x,y,x+split,b})};
            }
        }
    }
    const auto anatomy=pelvis.empty()?result.trunk.torso:mergeMasks(pelvis);
    if (paintedCrotch(anatomy.get(),{result.trunk.legs[0].mask,result.trunk.legs[1].mask},j.at("Pelvis")[0])) {
        result.pelvis=anatomy;
        result.trunk.pelvis=anatomy;
    }
    for (const auto& [name,layers] : panels) {
        const auto mask=mergeMasks(layers);
        if (!mask) continue;
        if (name.starts_with("Animal ear.")) {
            const auto width=mask->image.width,height=mask->image.height;
            const auto minimum=std::max(3.,std::nearbyint(width*.013));
            bool supported=false;
            for (std::size_t y=0;y<height && !supported;++y) {
                std::size_t count=0;
                for (std::size_t x=0;x<width;++x) count+=mask->image.rgba[(y*width+x)*4+3]>=96;
                supported=count>=minimum;
            }
            if (!supported) continue;
        }
        result.panels.emplace(name,mask);
    }
    if (!frills.empty()) {
        std::stable_sort(frills.begin(),frills.end(),[](const auto& a,const auto& b){return a->box[3]<b->box[3];});
        std::vector<double> heights;
        for (const auto& frill : frills) heights.push_back(frill->image.height);
        const auto typical=median(std::move(heights));
        auto begin=frills.begin();
        for (auto next=begin+1;next!=frills.end();++next) if ((*next)->box[3]-(*(next-1))->box[3]>typical*.45) {
            result.frills.push_back(mergeMasks(std::span(begin,next)));
            begin=next;
        }
        result.frills.push_back(mergeMasks(std::span(begin,frills.end())));
    }
    return result;
}
}
