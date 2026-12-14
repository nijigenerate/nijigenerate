#include "native_grid_scales.hpp"
#include <algorithm>
#include <cmath>
#include <limits>

namespace nijigenerate::autorig::deterministic::native_detail {

compat::Slice<float> registeredGridAxis(compat::Slice<double> desired) {
    double largest = 1.;
    for (const double value : desired) largest = std::max(largest, std::abs(value));
    const auto rounding = 8 * std::numeric_limits<float>::epsilon() * largest;
    // Anatomical landmarks can lie very close to an ordinary sampling knot.
    // Keep the grid from acquiring sliver cells at those coincidences.
    const double minSpacing = desired.size() < 2 ? 1e-4 : std::max(1e-4,
        (desired[desired.size()-1] - desired[0]) / (desired.size()-1) * .12);
    compat::Slice<double> nativeValues;
    compat::Slice<float> axis;
    for (const double value : desired) {
        if (!nativeValues.empty() && value - nativeValues[nativeValues.size() - 1] <=
            std::max(minSpacing, 1e-4 * std::max(std::abs(value),
                std::abs(nativeValues[nativeValues.size() - 1]))) + rounding) {
            if (value == desired[desired.size()-1] && axis.size() > 1)
                axis[axis.size()-1] = static_cast<float>(value);
            continue;
        }
        nativeValues.append(value);
        axis.append(static_cast<float>(value));
    }
    return axis;
}

} // namespace nijigenerate::autorig::deterministic::native_detail
