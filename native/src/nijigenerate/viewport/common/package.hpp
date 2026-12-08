#pragma once

#include <math/types.hpp>
#include <math/veca.hpp>
#include <cstddef>
#include <cstdint>

namespace nijigenerate::viewport::common {

nicxlive::core::math::Vec3Array ngCreateGridLineBuffer(std::size_t columns, std::size_t rows,
    const nicxlive::core::math::Vec2Array& vertices,
    const nicxlive::core::math::Vec2Array& deformation = {});
template<class SamplePoint>
nicxlive::core::math::Vec3Array ngCreateCurveLineBuffer(SamplePoint samplePoint) {
    constexpr std::size_t sampleCount = 100;
    nicxlive::core::math::Vec3Array lines((sampleCount - 1) * 2);
    for (std::size_t i = 1; i < sampleCount; ++i) {
        const auto endpoint = (i - 1) * 2;
        const auto from = samplePoint(static_cast<float>(static_cast<double>(i - 1) / sampleCount));
        const auto to = samplePoint(static_cast<float>(static_cast<double>(i) / sampleCount));
        lines.set(endpoint, {from.x, from.y, 0});
        lines.set(endpoint + 1, {to.x, to.y, 0});
    }
    return lines;
}
nicxlive::core::math::Vec3Array ngCreateCircleBuffer(nicxlive::core::math::Vec2 origin,
    nicxlive::core::math::Vec2 radii, std::uint32_t segments);
nicxlive::core::math::Vec3Array ngCreateRectBuffer(nicxlive::core::math::Vec2 from,
    nicxlive::core::math::Vec2 to);
nicxlive::core::math::Vec3Array ngCreateLineBuffer(nicxlive::core::math::Vec2 from,
    nicxlive::core::math::Vec2 to);

} // namespace nijigenerate::viewport::common
