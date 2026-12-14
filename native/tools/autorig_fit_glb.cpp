#include "autorig_fit_glb.hpp"

#include "../src/nijigenerate/autorig/fit3d/artwork.hpp"

#include <boost/json.hpp>
#include <imagefmt/reader.hpp>
#include <imagefmt/writer.hpp>
#include <bit>
#include <stdexcept>

namespace nijigenerate::autorig::fit3d::tool {
namespace {
namespace json=boost::json;
using detail::composite;
using detail::dominantColor;
using detail::inf;
using detail::resizeLanczos;
using detail::solidImage;

Image thumbnail(const Image& image,std::size_t limit) {
    if (image.width<=limit && image.height<=limit) return image;
    if (image.width>=image.height)
        return resizeLanczos(image,limit,std::max<std::size_t>(1,std::nearbyint(limit*double(image.height)/image.width)));
    return resizeLanczos(image,std::max<std::size_t>(1,std::nearbyint(limit*double(image.width)/image.height)),limit);
}

void word(Bytes& out,std::uint32_t v) {
    for (unsigned i=0;i<32;i+=8) out.push_back(static_cast<std::uint8_t>(v>>i));
}

json::array tuple(XYZ point) { return {point[0],point[1],point[2]}; }

std::uint32_t little(std::span<const std::uint8_t> bytes,std::size_t offset) {
    if (offset>bytes.size() || bytes.size()-offset<4) throw std::invalid_argument("Truncated adjusted head");
    std::uint32_t result=0;
    for (unsigned i=0;i<4;++i) result|=std::uint32_t(bytes[offset+i])<<(8*i);
    return result;
}


struct MeshPrimitive {
    std::vector<Triangle> faces;
    std::size_t material{};
};

class Glb {
public:
    Glb();
    void append(const FittedMesh& surface);
    Bytes write();
private:
    std::size_t material(std::string name,RGB color);
    std::size_t material(std::string name,const Image& image,bool cutout=false);
    void mesh(std::string name,std::span<const XYZ> points,std::span<const XY> uv,
        std::span<const MeshPrimitive> primitives,const json::object& details,
        std::span<const XYZ> vertexNormals);
    json::object document_;
    Bytes data_;
    std::size_t push(std::string_view collection,json::value value);
    std::size_t view(std::span<const std::uint8_t> data);
    std::size_t accessor(std::span<const XYZ> points,bool bounds);
    std::size_t accessor(std::span<const XY> uv);
    std::size_t accessor(std::span<const Triangle> faces);
};

Glb::Glb() : document_{{"asset",json::object{{"version","2.0"},{"generator","nijigenerate body template fitting"}}},
    {"scene",0},{"scenes",json::array{json::object{{"nodes",json::array{}}}}}} {
    for (const auto name : {"nodes","meshes","materials","images","textures","buffers","bufferViews","accessors"})
        document_[name]=json::array{};
}

std::size_t Glb::push(std::string_view collection,json::value value) {
    auto& items=document_.at(collection).as_array();
    items.push_back(std::move(value));
    return items.size()-1;
}

std::size_t Glb::view(std::span<const std::uint8_t> bytes) {
    while (data_.size()%4) data_.push_back(0);
    const auto offset=data_.size();
    data_.insert(data_.end(),bytes.begin(),bytes.end());
    return push("bufferViews",json::object{{"buffer",0},{"byteOffset",offset},{"byteLength",bytes.size()}});
}

std::size_t Glb::accessor(std::span<const XYZ> points,bool bounds) {
    Bytes bytes;
    XYZ low{inf,inf,inf},high{-inf,-inf,-inf};
    for (const auto p : points) for (std::size_t i=0;i<3;++i) {
        const auto value=static_cast<float>(p[i]);
        if (!std::isfinite(value)) throw std::invalid_argument("Nonfinite fitted coordinates");
        word(bytes,std::bit_cast<std::uint32_t>(value));
        low[i]=std::min(low[i],double(value)); high[i]=std::max(high[i],double(value));
    }
    json::object result{{"bufferView",view(bytes)},{"componentType",5126},{"count",points.size()},{"type","VEC3"}};
    if (bounds) { result["min"]=tuple(low); result["max"]=tuple(high); }
    return push("accessors",std::move(result));
}

std::size_t Glb::accessor(std::span<const XY> points) {
    Bytes bytes;
    for (const auto p : points) for (const auto value : p)
        word(bytes,std::bit_cast<std::uint32_t>(static_cast<float>(value)));
    return push("accessors",json::object{{"bufferView",view(bytes)},{"componentType",5126},
        {"count",points.size()},{"type","VEC2"}});
}

std::size_t Glb::accessor(std::span<const Triangle> faces) {
    Bytes bytes;
    for (const auto& face : faces) for (const auto index : face) word(bytes,index);
    return push("accessors",json::object{{"bufferView",view(bytes)},{"componentType",5125},
        {"count",faces.size()*3},{"type","SCALAR"}});
}

std::size_t Glb::material(std::string name,RGB color) {
    json::array colorFactor;
    for (const auto code : color) {
        const auto c=code/255.;
        colorFactor.push_back(c<=.04045?c/12.92:std::pow((c+.055)/1.055,2.4));
    }
    colorFactor.push_back(1.);
    return push("materials",json::object{{"name",name},{"pbrMetallicRoughness",json::object{
        {"metallicFactor",0},{"roughnessFactor",.88},{"baseColorFactor",std::move(colorFactor)}}}});
}

std::size_t Glb::material(std::string name,const Image& image,bool cutout) {
    namespace format=nicxlive::core::imagefmt;
    const auto png=format::writeImageMemory(format::png,static_cast<int>(image.width),
        static_cast<int>(image.height),image.rgba,4);
    if (png.error!=format::Error::none) throw std::runtime_error("Could not encode fitted artwork");
    const auto id=push("images",json::object{{"mimeType","image/png"},
        {"bufferView",view({png.buffer.data(),png.length})}});
    const auto texture=push("textures",json::object{{"source",id}});
    json::object result{{"name",name},{"pbrMetallicRoughness",json::object{{"metallicFactor",0},
        {"roughnessFactor",.88},{"baseColorTexture",json::object{{"index",texture}}}}}};
    if (cutout) { result["alphaMode"]="MASK"; result["alphaCutoff"]=.35; }
    return push("materials",std::move(result));
}

void Glb::mesh(std::string name,std::span<const XYZ> points,std::span<const XY> uv,
    std::span<const MeshPrimitive> primitives,const json::object& details,std::span<const XYZ> vertexNormals) {
    json::object attributes{{"POSITION",accessor(points,true)},{"NORMAL",accessor(vertexNormals,false)}};
    if (!uv.empty()) attributes["TEXCOORD_0"]=accessor(uv);
    json::array data;
    for (const auto& part : primitives) if (!part.faces.empty())
        data.emplace_back(json::object{{"attributes",attributes},{"indices",accessor(part.faces)},
            {"material",part.material}});
    const auto meshIndex=push("meshes",json::object{{"name",name},{"primitives",std::move(data)}});
    const auto node=push("nodes",json::object{{"name",name},{"mesh",meshIndex},{"extras",details}});
    document_["scenes"].as_array()[0].as_object()["nodes"].as_array().push_back(node);
}

void Glb::append(const FittedMesh& surface) {
    json::parse_options options;
    options.numbers=json::number_precision::precise;
    const auto parsed=json::parse(surface.metadata,{},options);
    auto details=parsed.as_object();
    if (surface.reverseRgb) {
        std::array<MeshPrimitive,2> primitives;
        primitives[0].material=material("Standard facial artwork",surface.frontMask->image);
        primitives[1].material=material("Standard head and mandible",*surface.reverseRgb);
        for (std::size_t i=0;i<surface.faces.size();++i)
            primitives[surface.textured[i]?0:1].faces.push_back(surface.faces[i]);
        mesh(surface.name,surface.points,surface.uv,primitives,details,surface.normals);
        return;
    }
    const auto& faces=surface.faces;
    std::vector<MeshPrimitive> primitives;
    if (surface.solidRgb) {
        primitives.push_back({faces,material(surface.name+" • solid skin",*surface.solidRgb)});
    } else {
        if (!surface.mask) throw std::invalid_argument("No source artwork for "+surface.name);
        const auto& mask=*surface.mask;
        const auto color=dominantColor(mask.image);
        const auto original=thumbnail((surface.frontMask?surface.frontMask:surface.mask)->image,768);
        RGB reverse{};
        for (std::size_t c=0;c<3;++c) reverse[c]=static_cast<std::uint8_t>(std::nearbyint(color[c]*.94));
        const auto solid=[](const Image& art,RGB rgb){
            return solidImage(art.width,art.height,{rgb[0],rgb[1],rgb[2],255});
        };
        std::size_t front,rear;
        if (surface.cutout) {
            auto back=solid(original,reverse);
            for (std::size_t i=3;i<back.rgba.size();i+=4) back.rgba[i]=original.rgba[i];
            front=material(surface.name+" • artwork",original,true);
            rear=material(surface.name+" • reverse",back,true);
        } else {
            auto backing=solid(original,color);
            composite(backing,original,0,0);
            front=material(surface.name+" • artwork",backing);
            if (surface.reverseMask) {
                const auto art=thumbnail(surface.reverseMask->image,768);
                auto reverseArt=solid(art,reverse);
                composite(reverseArt,art,0,0);
                rear=material(surface.name+" • reverse artwork",reverseArt);
            } else rear=material(surface.name+" • reverse",reverse);
        }
        primitives={{ {},front},{ {},rear}};
        for (std::size_t i=0;i<faces.size();++i) primitives[surface.textured[i]?0:1].faces.push_back(faces[i]);
    }
    json::array layers;
    if (surface.mask) for (const auto& name : surface.mask->names) layers.emplace_back(name);
    details["zone"]=surface.zone; details["source_layers"]=std::move(layers);
    details["vertices"]=surface.points.size(); details["triangles"]=surface.faces.size();
    mesh(surface.name,surface.points,surface.uv,primitives,details,surface.normals);
}

Bytes Glb::write() {
    while (data_.size()%4) data_.push_back(0);
    document_["buffers"]=json::array{json::object{{"byteLength",data_.size()}}};
    auto text=json::serialize(document_);
    while (text.size()%4) text.push_back(' ');
    Bytes output{'g','l','T','F'};
    word(output,2); word(output,static_cast<std::uint32_t>(28+text.size()+data_.size()));
    word(output,static_cast<std::uint32_t>(text.size())); word(output,0x4e4f534a);
    output.insert(output.end(),text.begin(),text.end());
    word(output,static_cast<std::uint32_t>(data_.size())); word(output,0x004e4942);
    output.insert(output.end(),data_.begin(),data_.end());
    return output;
}
}

FaceMesh readAdjustedHead(std::span<const std::uint8_t> bytes) {
    if (little(bytes,0)!=0x46546c67 || little(bytes,4)!=2 || little(bytes,8)!=bytes.size())
        throw std::invalid_argument("Invalid adjusted head GLB");
    const auto length=little(bytes,12);
    if (length>bytes.size()-28 || little(bytes,16)!=0x4e4f534a || little(bytes,24+length)!=0x004e4942)
        throw std::invalid_argument("Invalid adjusted head GLB chunks");
    const auto parsed=boost::json::parse(std::string_view(reinterpret_cast<const char*>(bytes.data()+20),length));
    const auto& doc=parsed.as_object();
    const auto binary=bytes.subspan(28+length);
    const auto getUnsigned=[](const auto& value,std::string_view key) {
        const auto* number=value.if_contains(key);
        return number?number->template to_number<std::size_t>():0;
    };
    const auto view=[&](std::size_t index) {
        const auto& record=doc.at("bufferViews").as_array().at(index).as_object();
        const auto start=getUnsigned(record,"byteOffset"),count=getUnsigned(record,"byteLength");
        if (start>binary.size() || count>binary.size()-start) throw std::invalid_argument("Invalid adjusted head buffer");
        return binary.subspan(start,count);
    };
    const auto access=[&](std::size_t index) {
        const auto& record=doc.at("accessors").as_array().at(index).as_object();
        const auto data=view(getUnsigned(record,"bufferView"));
        const auto offset=getUnsigned(record,"byteOffset");
        if (offset>data.size()) throw std::invalid_argument("Invalid adjusted head accessor");
        return data.subspan(offset);
    };
    const auto& primitives=doc.at("meshes").as_array().at(0).as_object().at("primitives").as_array();
    const auto& attrs=primitives.at(0).as_object().at("attributes").as_object();
    const auto points=access(getUnsigned(attrs,"POSITION")),uv=access(getUnsigned(attrs,"TEXCOORD_0"));
    if (points.size()%12 || uv.size()/8!=points.size()/12)
        throw std::invalid_argument("Invalid adjusted head vertex data");
    FaceMesh result;
    for (std::size_t i=0;i<points.size()/12;++i) {
        result.points.push_back({std::bit_cast<float>(little(points,i*12)),
            -std::bit_cast<float>(little(points,i*12+4)),std::bit_cast<float>(little(points,i*12+8))});
        result.uv.push_back({std::bit_cast<float>(little(uv,i*8)),std::bit_cast<float>(little(uv,i*8+4))});
    }
    for (std::size_t s=0;s<2;++s) {
        const auto index=getUnsigned(primitives.at(s).as_object(),"indices");
        const auto& record=doc.at("accessors").as_array().at(index).as_object();
        const auto values=access(index);
        const auto code=getUnsigned(record,"componentType"),count=getUnsigned(record,"count");
        const auto width=code==5125?4u:code==5123?2u:0u;
        if (!width || count%3 || count>values.size()/width) throw std::invalid_argument("Invalid adjusted head indices");
        const auto vertex=[&](std::size_t i) {
            const auto byte=i*width;
            const auto id=width==4?little(values,byte):std::uint32_t(values[byte])+(std::uint32_t(values[byte+1])<<8);
            if (id>=result.points.size()) throw std::invalid_argument("Adjusted head index out of range");
            return id;
        };
        for (std::size_t i=0;i<count;i+=3) result.faces[s].push_back({vertex(i),vertex(i+1),vertex(i+2)});
    }
    namespace format=nicxlive::core::imagefmt;
    auto image=format::readImage(view(getUnsigned(doc.at("images").as_array().at(0).as_object(),"bufferView")),4);
    if (image.e!=format::Error::none) throw std::invalid_argument("Cannot decode adjusted facial artwork");
    result.artwork={std::size_t(image.w),std::size_t(image.h),Bytes(image.buf8().begin(),image.buf8().end())};
    image.free();
    return result;
}

Bytes writeFitGlb(const FittedBody& body) {
    Glb glb;
    for (const auto& surface : body.meshes) glb.append(surface);
    return glb.write();
}
}
