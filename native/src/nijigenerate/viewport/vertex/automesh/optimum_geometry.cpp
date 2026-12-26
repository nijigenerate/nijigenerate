#include "optimum_detail.hpp"
#include <array>
#include <bit>

namespace nijigenerate::viewport::vertex::automesh::optimum::detail {
// Float-array specialization of Phobos std.algorithm.iteration.sumPairwise.
// Copyright Andrei Alexandrescu 2008-. BSL-1.0, phobos-optimum-sum.txt.
double sumWidths(compat::Slice<float> data) {
    if (data.empty()) return 0;
    std::array<double, 64> store;
    std::size_t index = 0;
    const auto collapse = [&](std::size_t k) {
        const auto lastToKeep = index - static_cast<std::uint32_t>(std::countr_zero(k + 1));
        while (index > lastToKeep) { store[index - 1] += store[index]; --index; }
    };
    const auto blocks = data.size() / 16;
    for (std::size_t k = 0; k < blocks; ++k) {
        store[index] = (((static_cast<double>(data[0]) + data[1]) + (static_cast<double>(data[2]) + data[3]))
            + ((static_cast<double>(data[4]) + data[5]) + (static_cast<double>(data[6]) + data[7])))
            + (((static_cast<double>(data[8]) + data[9]) + (static_cast<double>(data[10]) + data[11]))
            + ((static_cast<double>(data[12]) + data[13]) + (static_cast<double>(data[14]) + data[15])));
        data = data.slice(16, data.size());
        collapse(k);
        ++index;
    }
    std::size_t i = 0;
    for (const float value : data) { store[index] = value; collapse(i); ++index; ++i; }
    double sum = store[index - 1];
    for (std::size_t j = index - 1; j-- > 0;) sum += store[j];
    return 0.0 + sum;
}

} // namespace nijigenerate::viewport::vertex::automesh::optimum::detail
