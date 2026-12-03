#pragma once

#include "../native_stage.hpp"
#include <algorithm>

namespace nijigenerate::autorig::deterministic::native_detail {

// A composite is one draw unit outside its own scope.
inline std::vector<NodeRef> drawPath(NodeRef part) {
    std::vector<NodeRef> path{part};
    for (auto p=part->parentPtr();p;p=p->parentPtr())
        if (p->typeId()=="Composite" || p->typeId()=="DynamicComposite") path.push_back(p);
    std::reverse(path.begin(),path.end());
    return path;
}
}
