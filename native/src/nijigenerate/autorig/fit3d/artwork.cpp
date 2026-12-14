#include "artwork.hpp"

#include <numbers>
#include <stdexcept>

namespace nijigenerate::autorig::fit3d::detail {
namespace {
constexpr std::int64_t fixedPoint=std::int64_t{1}<<22;

using Coefficients=std::vector<std::vector<std::pair<std::size_t,std::int64_t>>>;
Coefficients rasterWeights(std::size_t input,std::size_t output,bool box) {
    const auto scale=double(input)/output, filter=std::max(1.,scale), support=(box?.5:3.)*filter;
    Coefficients weights(output);
    const auto sinc=[](double x) {
        return x==0. ? 1. : std::sin(x*std::numbers::pi)/(x*std::numbers::pi);
    };
    for (std::size_t i=0;i<output;++i) {
        const auto center=(i+.5)*scale;
        const auto first=std::max<std::ptrdiff_t>(0,static_cast<std::ptrdiff_t>(center-support+.5));
        const auto end=std::min<std::ptrdiff_t>(input,static_cast<std::ptrdiff_t>(center+support+.5));
        std::vector<double> row;
        double sum=0.;
        for (auto j=first;j<end;++j) {
            const auto t=(j-center+.5)/filter;
            const auto weight=box?double(t>-.5 && t<=.5):t>=-3. && t<3.?sinc(t)*sinc(t/3.):0.;
            row.push_back(weight); sum+=weight;
        }
        for (std::size_t j=0;j<row.size();++j)
            weights[i].push_back({first+j,std::llround(fixedPoint*row[j]/sum)});
    }
    return weights;
}

unsigned divide255(unsigned v) { return (v+(v>>8))>>8; }
}

std::string artworkKey(std::string_view name) {
    while (!name.empty() && (name.front()=='\0' || name.front()==' ')) name.remove_prefix(1);
    while (!name.empty() && (name.back()=='\0' || name.back()==' ')) name.remove_suffix(1);
    std::string result;
    for (std::size_t i=0;i<name.size();++i) {
        auto c=static_cast<unsigned char>(name[i]);
        if (c==0xef && i+2<name.size()) {
            const auto b=static_cast<unsigned char>(name[i+1]);
            const auto a=static_cast<unsigned char>(name[i+2]);
            const auto code=(c&15)*4096+(b&63)*64+(a&63);
            if (0xff01<=code && code<=0xff5e) { c=code-0xfee0; i+=2; }
        }
        result.push_back(c>='A' && c<='Z' ? c-'A'+'a' : c);
    }
    return result;
}

Image solidImage(std::size_t width,std::size_t height,std::array<std::uint8_t,4> color) {
    Image result{width,height,Bytes(width*height*4)};
    for (std::size_t i=0;i<result.rgba.size();i+=4)
        std::copy(color.begin(),color.end(),result.rgba.begin()+i);
    return result;
}

XY alphaCenter(const Mask& mask) {
    constexpr std::size_t size=48;
    const auto alpha=resizeAlpha(mask.image,size,size);
    double weight=0.;
    XY sum{};
    for (std::size_t y=0;y<size;++y) for (std::size_t x=0;x<size;++x) {
        const auto a=alpha[y*size+x];
        sum[0]+=(x+.5)*a;
        sum[1]+=(y+.5)*a;
        weight+=a;
    }
    if (!weight) return {(mask.box[0]+mask.box[2])*.5,(mask.box[1]+mask.box[3])*.5};
    return {mask.box[0]+sum[0]/weight*mask.image.width/size,mask.box[1]+sum[1]/weight*mask.image.height/size};
}

void composite(Image& target,const Image& layer,std::size_t left,std::size_t top) {
    constexpr unsigned precision=1<<7;
    for (std::size_t y=0;y<layer.height && y+top<target.height;++y)
        for (std::size_t x=0;x<layer.width && x+left<target.width;++x) {
            const auto source=(y*layer.width+x)*4;
            const auto destination=((y+top)*target.width+x+left)*4;
            const unsigned alpha=layer.rgba[source+3];
            if (!alpha) continue;
            const unsigned outAlpha=alpha*255+target.rgba[destination+3]*(255-alpha);
            const unsigned first=alpha*255*255*precision/outAlpha;
            const unsigned second=255*precision-first;
            for (int c=0;c<3;++c) {
                const auto color=layer.rgba[source+c]*first+target.rgba[destination+c]*second;
                target.rgba[destination+c]=static_cast<std::uint8_t>(divide255(color+128*precision)/precision);
            }
            target.rgba[destination+3]=static_cast<std::uint8_t>(divide255(outAlpha+128));
        }
}

Image crop(const Image& image,std::array<int,4> box) {
    auto result=solidImage(std::max(0,box[2]-box[0]),std::max(0,box[3]-box[1]),{0,0,0,0});
    const auto low=std::max(0,box[0]), high=std::min(static_cast<int>(image.width),box[2]);
    if (high<=low) return result;
    for (int row=std::max(0,box[1]);row<std::min(static_cast<int>(image.height),box[3]);++row) {
        const auto source=(row*image.width+low)*4;
        const auto destination=((row-box[1])*result.width+low-box[0])*4;
        std::copy_n(image.rgba.begin()+source,(high-low)*4,result.rgba.begin()+destination);
    }
    return result;
}

MaskPtr crop(const Mask& mask,std::array<int,4> box) {
    const std::array local{box[0]-mask.box[0],box[1]-mask.box[1],
        box[2]-mask.box[0],box[3]-mask.box[1]};
    return std::make_shared<Mask>(Mask{crop(mask.image,local),box,mask.names});
}

MaskPtr Artwork::mask(std::span<const std::string> names,bool required) const {
    std::vector<std::string> keys;
    for (const auto& name : names) keys.push_back(artworkKey(name));
    std::vector<const ArtworkLayer*> selected;
    for (const auto& layer : layers)
        if (std::find(keys.begin(),keys.end(),artworkKey(layer.name))!=keys.end()) selected.push_back(&layer);
    if (selected.empty()) {
        if (required) throw std::invalid_argument("The imported artwork has no matching layers");
        return {};
    }
    auto box=selected.front()->box;
    for (const auto* layer : selected) {
        box[0]=std::min(box[0],layer->box[0]); box[1]=std::min(box[1],layer->box[1]);
        box[2]=std::max(box[2],layer->box[2]); box[3]=std::max(box[3],layer->box[3]);
    }
    auto rgba=solidImage(box[2]-box[0],box[3]-box[1],{0,0,0,0});
    std::vector<std::string> sources;
    for (const auto* layer : selected) {
        composite(rgba,layer->image,layer->box[0]-box[0],layer->box[1]-box[1]);
        sources.push_back(layer->name);
    }
    std::array bounds{static_cast<int>(rgba.width),static_cast<int>(rgba.height),0,0};
    for (std::size_t row=0;row<rgba.height;++row) for (std::size_t column=0;column<rgba.width;++column)
        if (rgba.rgba[(row*rgba.width+column)*4+3]>=32) {
            bounds[0]=std::min(bounds[0],static_cast<int>(column));
            bounds[1]=std::min(bounds[1],static_cast<int>(row));
            bounds[2]=std::max(bounds[2],static_cast<int>(column)+1);
            bounds[3]=std::max(bounds[3],static_cast<int>(row)+1);
        }
    if (bounds[0]>=bounds[2] || bounds[1]>=bounds[3]) throw std::invalid_argument("No visible pixels for the selected artwork layers");
    auto image=crop(rgba,bounds);
    const auto x=box[0],y=box[1];
    box={x+bounds[0],y+bounds[1],x+bounds[2],y+bounds[3]};
    return std::make_shared<Mask>(Mask{std::move(image),box,std::move(sources)});
}

static Image resizeRaster(const Image& image,std::size_t width,std::size_t height,bool box) {
    if (image.width==width && image.height==height) return image;
    auto premultiplied=image.rgba;
    for (std::size_t i=0;i<premultiplied.size();i+=4)
        for (std::size_t c=0;c<3;++c)
            premultiplied[i+c]=static_cast<std::uint8_t>((premultiplied[i+c]*premultiplied[i+3]+127)/255);
    const auto x=rasterWeights(image.width,width,box),y=rasterWeights(image.height,height,box);
    Bytes horizontal(width*image.height*4);
    Image result{width,height,Bytes(width*height*4)};
    for (std::size_t r=0;r<image.height;++r) for (std::size_t c=0;c<width;++c)
        for (std::size_t channel=0;channel<4;++channel) {
            auto value=fixedPoint/2;
            for (const auto& [i,w] : x[c]) value+=premultiplied[(r*image.width+i)*4+channel]*w;
            horizontal[(r*width+c)*4+channel]=static_cast<std::uint8_t>(std::clamp<std::int64_t>(value/fixedPoint,0,255));
        }
    for (std::size_t r=0;r<height;++r) for (std::size_t c=0;c<width;++c)
        for (std::size_t channel=0;channel<4;++channel) {
            auto value=fixedPoint/2;
            for (const auto& [i,w] : y[r]) value+=horizontal[(i*width+c)*4+channel]*w;
            result.rgba[(r*width+c)*4+channel]=static_cast<std::uint8_t>(std::clamp<std::int64_t>(value/fixedPoint,0,255));
        }
    for (std::size_t i=0;i<result.rgba.size();i+=4) if (result.rgba[i+3]!=0)
        for (std::size_t c=0;c<3;++c)
            result.rgba[i+c]=static_cast<std::uint8_t>(std::min(255,result.rgba[i+c]*255/result.rgba[i+3]));
    return result;
}

Image resizeLanczos(const Image& image,std::size_t width,std::size_t height) {
    return resizeRaster(image,width,height,false);
}

Image resizeBox(const Image& image,std::size_t width,std::size_t height) {
    return resizeRaster(image,width,height,true);
}

RGB dominantColor(const Image& source) {
    const auto palette=resizeLanczos(source,64,64);
    std::map<RGB,std::size_t> count;
    std::vector<RGB> order,opaque;
    for (std::size_t i=0;i<palette.rgba.size();i+=4) if (palette.rgba[i+3]>190) {
        const RGB rgb{palette.rgba[i],palette.rgba[i+1],palette.rgba[i+2]};
        const RGB bin{static_cast<std::uint8_t>(rgb[0]/24),static_cast<std::uint8_t>(rgb[1]/24),
            static_cast<std::uint8_t>(rgb[2]/24)};
        auto [entry,inserted]=count.try_emplace(bin,0);
        if (inserted) order.push_back(bin);
        ++entry->second; opaque.push_back(rgb);
    }
    if (order.empty()) return {142,142,142};
    const auto bin=*std::max_element(order.begin(),order.end(),[&](RGB a,RGB b){return count[a]<count[b];});
    std::array<std::vector<double>,3> channels;
    for (const auto rgb : opaque)
        if (std::abs(rgb[0]/24-bin[0])<=1 && std::abs(rgb[1]/24-bin[1])<=1 && std::abs(rgb[2]/24-bin[2])<=1)
            for (std::size_t c=0;c<3;++c) channels[c].push_back(rgb[c]);
    RGB result{};
    for (std::size_t c=0;c<3;++c) result[c]=static_cast<std::uint8_t>(std::nearbyint(median(std::move(channels[c]))));
    return result;
}

}
