#include "neutral.hpp"
#include <nijigenerate/ext/nodes/standard_depth_slot.hpp>

#include <imagefmt/reader.hpp>
#include <boost/json.hpp>
#include <stdexcept>

namespace nijigenerate::autorig::fit3d::detail {
namespace {
using Json=boost::json::object;
using Matrix=std::array<std::array<double,4>,4>;
constexpr Matrix identity{{{1.,0.,0.,0.},{0.,1.,0.,0.},{0.,0.,1.,0.},{0.,0.,0.,1.}}};

std::span<const std::uint8_t> take(std::span<const std::uint8_t>& bytes,std::size_t size) {
    if (size>bytes.size()) throw std::invalid_argument("Truncated INX input");
    const auto field=bytes.first(size);
    bytes=bytes.subspan(size);
    return field;
}

std::string_view text(std::span<const std::uint8_t> buffer) {
    return {reinterpret_cast<const char*>(buffer.data()),buffer.size()};
}

std::uint32_t number(std::span<const std::uint8_t>& buffer) {
    std::uint32_t result=0;
    for (const auto b : take(buffer,4)) result=(result<<8)|b;
    return result;
}

std::string field(const Json& node,std::string_view key) {
    const auto* value=node.if_contains(key);
    return value && value->is_string()?std::string(value->as_string()):std::string{};
}

double number(const Json& node,std::string_view key,double fallback) {
    const auto* value=node.if_contains(key);
    return value && value->is_number()?value->to_number<double>():fallback;
}

bool flag(const Json& node,std::string_view key,bool fallback) {
    const auto* value=node.if_contains(key);
    return value && value->is_bool()?value->as_bool():fallback;
}

std::vector<double> values(const Json& node,std::string_view key) {
    std::vector<double> result;
    if (const auto* value=node.if_contains(key); value && value->is_array())
        for (const auto& item : value->as_array()) result.push_back(item.to_number<double>());
    return result;
}

Matrix multiply(const Matrix& a,const Matrix& b) {
    Matrix result{};
    for (std::size_t i=0;i<4;++i) for (std::size_t j=0;j<4;++j)
        for (std::size_t k=0;k<4;++k) result[i][j]+=a[i][k]*b[k][j];
    return result;
}

Matrix transform(const Json& node,bool plane=false) {
    auto matrix=identity;
    const auto& t=node.at("transform").as_object();
    const auto position=values(t,"trans"),rot=values(t,"rot"),scale=values(t,"scale");
    const auto rx=plane?0.:rot.at(0),ry=plane?0.:rot.at(1);
    const auto cx=std::cos(rx),cy=std::cos(ry),cz=std::cos(rot.at(2));
    const auto sx=std::sin(rx),sy=std::sin(ry),sz=std::sin(rot.at(2));
    matrix[0]={(cz*cy)*scale.at(0),(cz*sy*sx-sz*cx)*scale.at(1),cz*sy*cx+sz*sx,position.at(0)};
    matrix[1]={(sz*cy)*scale[0],(sz*sy*sx+cz*cx)*scale[1],sz*sy*cx-cz*sx,position.at(1)};
    matrix[2]={-sy*scale[0],cy*sx*scale[1],cy*cx,position.at(2)};
    return matrix;
}

XYZ world(XYZ p,const Matrix& matrix) {
    XYZ result{};
    for (std::size_t row=0;row<3;++row)
        result[row]=matrix[row][0]*p[0]+matrix[row][1]*p[1]+matrix[row][2]*p[2]+matrix[row][3];
    return result;
}

XY inversePlane(XY p,const Matrix& m) {
    const auto x=p[0]-m[0][3],y=p[1]-m[1][3];
    const auto det=m[0][0]*m[1][1]-m[0][1]*m[1][0];
    return {(m[1][1]*x-m[0][1]*y)/det,(m[0][0]*y-m[1][0]*x)/det};
}

Image sourceImage(const ArtworkPixels& pixels) {
    const auto width=std::int64_t(pixels.box[2])-pixels.box[0];
    const auto height=std::int64_t(pixels.box[3])-pixels.box[1];
    if (width<=0 || height<=0 || std::uint64_t(width)>pixels.rgba.size()/4/std::uint64_t(height) ||
        std::uint64_t(width)*std::uint64_t(height)*4!=pixels.rgba.size())
        throw std::invalid_argument("Invalid fitting source artwork extent");
    return {static_cast<std::size_t>(width),static_cast<std::size_t>(height),pixels.rgba};
}

Image decode(std::span<const std::uint8_t> bytes) {
    namespace format=nicxlive::core::imagefmt;
    auto image=format::readImage(bytes,4);
    if (image.e!=format::Error::none) throw std::invalid_argument("Cannot decode INX part texture");
    Image result{static_cast<std::size_t>(image.w),static_cast<std::size_t>(image.h),
        Bytes(image.buf8().begin(),image.buf8().end())};
    image.free();
    return result;
}

MaskPtr raster(const Json& part,const Matrix& matrix,const Image& texture,std::string name) {
    const auto* mesh=part.if_contains("mesh");
    if (!mesh || !mesh->is_object()) return {};
    const auto uv=values(mesh->as_object(),"uvs"),vertices=values(mesh->as_object(),"verts");
    if (uv.size()<6 || uv.size()!=vertices.size()) return {};
    std::array<std::vector<double>,2> offsets;
    for (std::size_t i=0;i<uv.size();i+=2) {
        offsets[0].push_back(vertices[i]-uv[i]*texture.width);
        offsets[1].push_back(vertices[i+1]-uv[i+1]*texture.height);
    }
    const auto x=median(std::move(offsets[0])),y=median(std::move(offsets[1]));
    auto low=XY{inf,inf},high=XY{-inf,-inf};
    for (const auto a : {x,x+texture.width}) for (const auto b : {y,y+texture.height}) {
        const auto p=world({a,b,0.},matrix);
        for (std::size_t k=0;k<2;++k) { low[k]=std::min(low[k],p[k]); high[k]=std::max(high[k],p[k]); }
    }
    if (!std::isfinite(low[0]) || !std::isfinite(low[1]) || high[0]-low[0]>12000. || high[1]-low[1]>12000. ||
        std::abs(matrix[0][0]*matrix[1][1]-matrix[0][1]*matrix[1][0])<1.e-9) return {};
    const std::array box{int(std::floor(low[0])),int(std::floor(low[1])),
        int(std::ceil(high[0])),int(std::ceil(high[1]))};
    auto image=solidImage(box[2]-box[0],box[3]-box[1],{0,0,0,0});
    std::array bounds{int(image.width),int(image.height),0,0};
    for (int r=0;r<static_cast<int>(image.height);++r) for (int c=0;c<static_cast<int>(image.width);++c) {
        const auto p=inversePlane({box[0]+c+.5,box[1]+r+.5},matrix);
        const auto u=static_cast<int>(std::floor(p[0]-x)),v=static_cast<int>(std::floor(p[1]-y));
        if (u<0 || v<0 || u>=static_cast<int>(texture.width) || v>=static_cast<int>(texture.height)) continue;
        const auto source=(v*texture.width+u)*4,dest=(r*image.width+c)*4;
        std::copy_n(texture.rgba.begin()+source,4,image.rgba.begin()+dest);
        if (image.rgba[dest+3]>=32) {
            bounds[0]=std::min(bounds[0],c); bounds[1]=std::min(bounds[1],r);
            bounds[2]=std::max(bounds[2],c+1); bounds[3]=std::max(bounds[3],r+1);
        }
    }
    if (bounds[0]>=bounds[2] || bounds[1]>=bounds[3]) return {};
    auto clipped=crop(image,bounds);
    const std::array extent{bounds[0]+box[0],bounds[1]+box[1],bounds[2]+box[0],bounds[3]+box[1]};
    return std::make_shared<Mask>(Mask{std::move(clipped),extent,{std::move(name)}});
}
}

NeutralModel readNeutralModel(std::span<const std::uint8_t> bytes,const SourceArtwork* artwork,
        const RigSources* sources) {
    if (text(take(bytes,8))!=std::string_view("TRNSRTS\0",8)) throw std::invalid_argument("Expected an INX model");
    const auto length=number(bytes);
    boost::json::parse_options options;
    options.max_depth=256;
    const auto document=boost::json::parse(text(take(bytes,length)),{},options);
    if (text(take(bytes,8))!="TEX_SECT") throw std::invalid_argument("Missing INX texture section");
    const auto count=number(bytes);
    if (count>bytes.size()/5) throw std::invalid_argument("Invalid INX texture count");
    std::vector<std::span<const std::uint8_t>> images;
    for (std::uint32_t i=0;i<count;++i) {
        const auto size=number(bytes);
        take(bytes,1);
        images.push_back(take(bytes,size));
    }
    NeutralModel model;
    XY origin{};
    if (artwork) {
        if (artwork->composite.box[0]!=0 || artwork->composite.box[1]!=0)
            throw std::invalid_argument("The fitting composite must cover the source canvas from its origin");
        model.composite=sourceImage(artwork->composite);
        origin={model.composite.width*.5,model.composite.height*.5};
        for (std::size_t i=3;i<model.composite.rgba.size();i+=4) model.composite.rgba[i]=255;
    }
    const auto canvas=[&](XYZ p) { return XYZ{p[0]+origin[0],p[1]+origin[1],p[2]}; };
    std::map<std::size_t,Image> textures;
    std::map<std::string,LayerFrame,std::less<>> semanticParts;
    auto lower=XY{inf,inf},upper=XY{-inf,-inf};
    const auto visit=[&](auto&& self,const Json& node,const Matrix& parent,const Matrix& parentPlane,
        Matrix rigPlane,bool selectedRig,double order,bool active)->void {
        auto name=field(node,"name");
        while (!name.empty() && (name.back()=='\0' || name.back()==' ')) name.pop_back();
        const auto type=field(node,"type");
        const auto locked=flag(node,"lockToRoot",false);
        const auto matrix=locked?transform(node):multiply(parent,transform(node));
        const auto plane=locked?transform(node,true):multiply(parentPlane,transform(node,true));
        order+=number(node,"zsort",0.);
        active=active && flag(node,"enabled",true);
        if (type=="DepthRigRoot") {
            rigPlane=plane;
            selectedRig=!sources || number(node,"uuid",-1.)==sources->root;
        }
        if (selectedRig && type=="DepthBone") {
            auto slot=number(node,"standardSlot",0.);
            if (sources) {
                const auto member=sources->bones.find(node.at("uuid").to_number<std::uint32_t>());
                slot=member==sources->bones.end() ? 0. : member->second;
            }
            for (const auto& spec : ext::nodes::standardDepthSlots) {
                if (slot!=static_cast<unsigned>(spec.slot)) continue;
                const std::string key(spec.templateKey);
                const auto position=canvas(world({},plane));
                if (!model.joints.emplace(key,position).second)
                    throw std::invalid_argument("Duplicate anatomical slot in the saved skeleton");
                const auto restHead=values(node,"restHead"),restTail=values(node,"restTail");
                if (restHead.size()==3 && restTail.size()==3)
                    model.bones.emplace(key,DepthBone{position,
                    canvas(world({restHead[0],restHead[1],restHead[2]},rigPlane)),
                    canvas(world({restTail[0],restTail[1],restTail[2]},rigPlane))});
                break;
            }
        }
        if (type=="Part" && !name.empty() && !name.starts_with('#')) {
            LayerFrame meaning;
            if (sources) {
                const auto id=node.at("uuid").to_number<std::uint32_t>();
                if (const auto it=sources->parts.find(id);it!=sources->parts.end()) meaning=it->second;
            }
            const auto key=artworkKey(name);
            semanticParts[key]=meaning;
            if (active) model.drawOrder[key]=order;
            const auto refs=values(node,"textures");
            if (!artwork && !refs.empty() && 0.<=refs[0] && refs[0]<images.size()) {
                const auto slot=static_cast<std::size_t>(refs[0]);
                auto [it,inserted]=textures.try_emplace(slot);
                if (inserted) it->second=decode(images[slot]);
                if (auto mask=raster(node,matrix,it->second,name)) {
                    const auto visible=active && number(node,"opacity",1.)>.001;
                    if (visible) {
                        lower[0]=std::min(lower[0],double(mask->box[0])); lower[1]=std::min(lower[1],double(mask->box[1]));
                        upper[0]=std::max(upper[0],double(mask->box[2])); upper[1]=std::max(upper[1],double(mask->box[3]));
                    }
                    model.layers.push_back({std::move(mask),meaning.region,meaning.category,meaning.side,order,visible});
                }
            }
        }
        if (const auto* children=node.if_contains("children"))
            for (const auto& item : children->as_array())
                self(self,item.as_object(),matrix,plane,rigPlane,selectedRig,order,active);
    };
    visit(visit,document.as_object().at("nodes").as_object(),identity,identity,identity,false,0.,true);
    if (artwork) {
        lower={0.,0.};
        upper={double(model.composite.width),double(model.composite.height)};
        for (const auto& layer : artwork->layers) for (const auto& name : layer.names) {
            const auto key=artworkKey(name);
            if (key.empty() || key.starts_with('#')) continue;
            const auto meaning=semanticParts.find(key);
            const auto frame=meaning==semanticParts.end()?LayerFrame{}:meaning->second;
            const auto rank=model.drawOrder.find(key);
            const auto order=rank==model.drawOrder.end()?0.:rank->second;
            auto mask=std::make_shared<Mask>(Mask{sourceImage(layer),layer.box,{name}});
            model.layers.push_back({std::move(mask),frame.region,frame.category,frame.side,order,true});
        }
    }
    if (sources && model.joints.size()!=sources->bones.size())
        throw std::invalid_argument("Saved skeleton does not match the rig target associations");
    if (!model.joints.contains("Pelvis") || !(upper[1]>lower[1]))
        throw std::invalid_argument("INX model needs visible artwork and its saved DepthBones");
    model.frame={model.joints.at("Pelvis")[0],upper[1],1.68/(upper[1]-lower[1])};
    return model;
}
}
