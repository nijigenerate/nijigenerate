#include "fit.hpp"
#include "template_fit.hpp"

#include <stdexcept>

namespace nijigenerate::autorig::fit3d {
FittedBody ngFitBody3d(const Template& model,std::span<const PartDeformation> parts,Frame frame) {
    if (parts.empty() || !(frame.scale>0. && std::isfinite(frame.scale)))
        throw std::invalid_argument("The fitted M40 body requires parts and a finite projection frame");
    detail::M40TemplateFit fitter(model);
    FittedBody result{frame,{}};
    result.meshes.reserve(parts.size());
    std::map<const ArtworkPixels*,MaskPtr> decoded;
    for (const auto& part : parts) {
        detail::Surface guide;
        guide.name=part.name.empty()?part.templatePart:part.name;
        guide.zone=part.zone;
        guide.solidRgb=part.solidRgb;
        if (part.artwork) {
            auto [entry,inserted]=decoded.try_emplace(part.artwork.get());
            if (inserted) {
                const auto& source=*part.artwork;
                const auto width=source.box[2]-source.box[0], height=source.box[3]-source.box[1];
                if (width<=0 || height<=0 ||
                    source.rgba.size()!=static_cast<std::size_t>(width)*height*4u)
                    throw std::invalid_argument("Inconsistent source artwork bounds for "+guide.name);
                entry->second=std::make_shared<Mask>(Mask{
                    {static_cast<std::size_t>(width),static_cast<std::size_t>(height),source.rgba},
                    source.box,source.names});
            }
            guide.mask=entry->second;
        }
        detail::Surface surface;
        if (const auto* chart=std::get_if<SectionFit>(&part.deformation)) {
            if (chart->sections.size()<2 || !(chart->interval[0]<chart->interval[1]))
                throw std::invalid_argument("Invalid M40 section guide for "+guide.name);
            guide.sections.emplace();
            for (const auto& section : chart->sections) {
                guide.sections->centers.push_back(section.center);
                guide.sections->normals.push_back(section.normal);
                guide.sections->radius.push_back(section.radius);
                guide.sections->depth.push_back(section.depth);
            }
            surface=fitter.fit(part.templatePart,guide,chart->interval,guide.name);
        } else {
            const auto& vertices=std::get<std::vector<XYZ>>(part.deformation);
            if (vertices.size()!=model.parts.at(part.templatePart).vertices.size())
                throw std::invalid_argument("Fitted M40 vertices must correspond to the JSON mesh for "+guide.name);
            surface=fitter.makeSurface(part.templatePart,guide.name,vertices,guide);
        }
        result.meshes.push_back(detail::fittedMesh(std::move(surface),frame));
    }
    return result;
}
}
