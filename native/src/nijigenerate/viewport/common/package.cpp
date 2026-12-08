#include "package.hpp"
#include <cmath>
#include <cstdint>
#include <limits>

namespace nijigenerate::viewport::common {
namespace {
namespace math = nicxlive::core::math;

#if defined(_WIN32) && defined(_MSC_VER)
// LDC's default MSVC target maps D real to IEEE binary64.
using SourceReal = double;
static_assert(sizeof(SourceReal) == 8 && std::numeric_limits<SourceReal>::digits == 53);
constexpr SourceReal sourcePi = 0x1.921fb54442d18p+1;
#else
// Other LDC default targets follow their native C long-double ABI.
using SourceReal = long double;
constexpr SourceReal sourcePi = 0x1.921fb54442d18469898cc51701b84p+1L;
#endif

float circleAngle(std::uint64_t index, std::uint32_t segments) {
    const auto twiceIndex = index * std::uint64_t{2};
    const SourceReal product = static_cast<SourceReal>(twiceIndex) * sourcePi;
    const SourceReal quotient = product / static_cast<SourceReal>(segments);
    return static_cast<float>(quotient);
}
} // namespace

math::Vec3Array ngCreateGridLineBuffer(std::size_t columns, std::size_t rows,
    const math::Vec2Array& vertices, const math::Vec2Array& deformation) {
    if (columns < 2 || rows < 2 || columns * rows != vertices.size()) return {};

    const bool haveDeform = deformation.size() == vertices.size();
    const auto point = [&](std::size_t index) {
        auto position = vertices.at(index);
        if (haveDeform) position = position + deformation.at(index);
        return math::Vec3{position.x, position.y, 0};
    };
    const auto edgeCount = rows * (columns - 1) + columns * (rows - 1);
    math::Vec3Array lines(edgeCount * 2);
    std::size_t endpoint = 0;
    for (std::size_t y = 0; y < rows; ++y) {
        for (std::size_t x = 0; x < columns; ++x) {
            const auto index = y * columns + x;
            const auto start = point(index);
            if (x + 1 < columns) {
                lines.set(endpoint++, start);
                lines.set(endpoint++, point(index + 1));
            }
            if (y + 1 < rows) {
                lines.set(endpoint++, start);
                lines.set(endpoint++, point(index + columns));
            }
        }
    }
    return lines;
}

nicxlive::core::math::Vec3Array ngCreateCircleBuffer(nicxlive::core::math::Vec2 origin,
    nicxlive::core::math::Vec2 radii, std::uint32_t segments) {
    math::Vec3Array lines(std::size_t{segments} * 2);
    const auto pointAt = [&](std::uint64_t index) {
        const auto theta = circleAngle(index, segments);
        const float xOffset = radii.x * std::sin(theta);
        const float yOffset = radii.y * std::cos(theta);
        const math::Vec2 point{origin.x + xOffset, origin.y + yOffset};
        return math::Vec3{point.x, point.y, 0.0f};
    };
    for (std::uint32_t index = 0; index < segments; ++index) {
        const auto endpoint = std::size_t{index} * 2;
        lines.set(endpoint, pointAt(index));
        lines.set(endpoint + 1, pointAt(static_cast<std::uint64_t>(index) + 1));
    }
    return lines;
}

nicxlive::core::math::Vec3Array ngCreateRectBuffer(nicxlive::core::math::Vec2 from,
    nicxlive::core::math::Vec2 to) {
    return math::Vec3Array{math::Vec3{from.x, from.y, 0.0f}, math::Vec3{to.x, from.y, 0.0f},
        math::Vec3{to.x, from.y, 0.0f}, math::Vec3{to.x, to.y, 0.0f},
        math::Vec3{to.x, to.y, 0.0f}, math::Vec3{from.x, to.y, 0.0f},
        math::Vec3{from.x, to.y, 0.0f}, math::Vec3{from.x, from.y, 0.0f}};
}

nicxlive::core::math::Vec3Array ngCreateLineBuffer(nicxlive::core::math::Vec2 from,
    nicxlive::core::math::Vec2 to) {
    return math::Vec3Array{math::Vec3{from.x, from.y, 0.0f}, math::Vec3{to.x, to.y, 0.0f}};
}

} // namespace nijigenerate::viewport::common
