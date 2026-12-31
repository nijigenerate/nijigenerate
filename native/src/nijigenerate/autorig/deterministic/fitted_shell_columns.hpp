#pragma once

#include "fitted_shell.hpp"

namespace nijigenerate::autorig::deterministic::native_detail::shell {

// A complete painted chest lobe has corresponding top and bottom supports
// on its own front-connected volume. Compare their changes at equal fractions
// of the width after fitting yaw. Measuring at fixed screen X would mistake
// the horizontal travel of a sloping rim for a change in height.
inline void fitOutlineColumns(const Profile& rest,const Profile& posed,std::span<const XY> drawing,
        std::span<const XY> inherited,std::span<const Face> faces,const std::vector<bool>& pinned,
        std::vector<XY>& mesh,std::span<const double> freedom={}) {
    if (drawing.empty() || drawing.size()!=inherited.size()) return;
    const Profile paint(drawing),current(inherited,{},drawing);
    for (unsigned d=0;d<2;++d)
        if (rest.bounds[d].width()<=1.e-6 || posed.bounds[d].width()<=1.e-6 ||
                paint.bounds[d].width()<=1.e-6 || current.bounds[d].width()<=1.e-6) return;
    const Correction correction(rest,posed,paint,current);
    const auto before=mesh;
    for (std::size_t i=0;i<mesh.size();++i) if (!pinned[i]) {
        const auto p=mesh[i];
        const auto j=int(current.station(1,p[0])+.5);
        if (!current.rows[1][j].valid() || !paint.rows[1][j].valid() ||
                !rest.rows[1][j].valid() || !posed.rows[1][j].valid()) continue;
        const auto dy=correction.delta(p)[1];
        mesh[i][1]+=freedom.empty() ? dy : dy*freedom[i];
    }
    smoothFit(before,faces,pinned,mesh);
    constrain(before,faces,pinned,mesh);
}

} // namespace nijigenerate::autorig::deterministic::native_detail::shell
