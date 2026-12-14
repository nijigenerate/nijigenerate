#include "fit.hpp"
#include "m40_body_embedded.hpp"
#include "m40_garments_embedded.hpp"

#include <boost/json.hpp>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace nijigenerate::autorig::fit3d {
namespace {
namespace json = boost::json;

double number(const json::value& value) {
    const double result = value.to_number<double>();
    if (!std::isfinite(result)) throw std::invalid_argument("Nonfinite body surface coordinate");
    return result;
}

template<std::size_t N>
std::array<double, N> tuple(const json::value& value) {
    const auto& array = value.as_array();
    if (array.size() != N) throw std::invalid_argument("Invalid body surface coordinate dimension");
    std::array<double, N> result{};
    for (std::size_t index = 0; index < N; ++index) result[index] = number(array[index]);
    return result;
}

template<std::size_t N>
std::vector<std::array<double, N>> tuples(const json::value& value) {
    std::vector<std::array<double, N>> result;
    result.reserve(value.as_array().size());
    for (const auto& entry : value.as_array()) result.push_back(tuple<N>(entry));
    return result;
}
}

Template ngReadBodySurfaceTemplate(std::string_view text) {
    const auto document = json::parse(text).as_object();
    if (document.at("schema_version").as_string() != "autorig-body-surface/1" ||
        document.at("units").as_string() != "meters" ||
        document.at("axes").as_array() != json::array{"right", "down", "front"})
        throw std::invalid_argument("Unsupported AutoRig body surface schema or coordinate system");
    Template body;
    body.sourceSha256 = document.at("source_sha256").as_string();
    for (const auto& entry : document.at("parts").as_array()) {
        const auto& fields = entry.as_object();
        Part part;
        part.name = fields.at("name").as_string();
        part.pivot = tuple<3>(fields.at("pivot"));
        part.vertices = tuples<3>(fields.at("positions"));
        part.normals = tuples<3>(fields.at("normals"));
        part.uv = tuples<2>(fields.at("uv"));
        if (part.name.empty() || part.vertices.empty() ||
            (!part.uv.empty() && part.uv.size() != part.vertices.size()) ||
            (!part.normals.empty() && part.normals.size() != part.vertices.size()))
            throw std::invalid_argument("Invalid M40 template vertex streams");
        for (const auto& value : fields.at("primitives").as_array()) {
            const auto& mesh = value.as_object();
            Primitive primitive;
            primitive.material = static_cast<int>(mesh.at("material").as_int64());
            const auto& indices = mesh.at("indices").as_array();
            if (indices.empty() || indices.size() % 3 != 0)
                throw std::invalid_argument("Invalid M40 triangle stream");
            for (std::size_t face = 0; face < indices.size(); face += 3) {
                Triangle triangle{};
                for (std::size_t corner = 0; corner < 3; ++corner) {
                    const auto index = indices[face + corner].to_number<std::uint64_t>();
                    if (index >= part.vertices.size() || index > std::numeric_limits<std::uint32_t>::max())
                        throw std::invalid_argument("M40 template index is out of range");
                    triangle[corner] = static_cast<std::uint32_t>(index);
                }
                primitive.triangles.push_back(triangle);
            }
            part.primitives.push_back(std::move(primitive));
        }
        auto name = part.name;
        if (part.primitives.empty() || !body.parts.emplace(std::move(name), std::move(part)).second)
            throw std::invalid_argument("Invalid or duplicate M40 template part");
    }
    if (body.parts.empty()) throw std::invalid_argument("No M40 meshes in the body template");
    return body;
}

const Template& ngM40BodySurfaceTemplate() {
    static const Template result = [] {
        std::string source;
        for (const auto chunk : detail::m40TemplateChunks) source += chunk;
        return ngReadBodySurfaceTemplate(source);
    }();
    return result;
}

std::string_view ngM40GarmentLibrary() {
    static const auto library=[] {
        std::string data;
        for (const auto chunk : detail::garmentLibraryChunks) data+=chunk;
        return data;
    }();
    return library;
}
} // namespace nijigenerate::autorig::fit3d
