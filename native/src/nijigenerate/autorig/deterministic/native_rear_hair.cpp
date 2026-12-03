#include "native_stage.hpp"
#include "detail/native_stage.hpp"
#include "detail/evidence.hpp"
#include "controls_projection.hpp"
#include "observation.hpp"
namespace nijigenerate::autorig::deterministic::native_detail {
using namespace evidence::detail;
RearCapPlan planRearCap(Json state, Json program, Task task) {
    RearCapPlan plan{nativeString(indexNative(state,"model_sha256")),core::settings::SettingsJsonArray{}};
    const auto cap=program.sourceObjectRef().if_contains("rear_hair_surface");
    if (!cap) return plan;
    const auto id=uuid(indexNative(*cap,"part"));
    if (!task->acceptsTarget(id)) return plan;
    Json material;
    for (const auto& item : indexNative(state,"materials").sourceArrayValue())
        if (uuid(indexNative(item,"uuid"))==id) { material=item; break; }
    if (material.is_null()) return plan;
    const auto points=ngRigPoints(indexNative(observation::ngRigAlphaContour(material,task),"points"));
    core::settings::SettingsJsonArray silhouettes;
    for (const auto& target : indexNative(state,"targets").sourceArrayValue()) {
        if (uuid(indexNative(target,"part"))!=id) continue;
        const auto f=ngRigNumbers(indexNative(target,"parent_to_root"));
        const double det=f[0]*f[4]-f[1]*f[3];
        const auto xs=ngRigNumbers(indexNative(target,"xs")),ys=ngRigNumbers(indexNative(target,"ys"));
        for (const auto& key : indexNative(state,"native_head_keys").sourceArrayValue()) {
            if (indexNative(key,"grid")!=indexNative(target,"grid")) continue;
            contracts::ngRigCheckpoint(task);
            const auto packed=ngRigNumbers(indexNative(key,"offsets"));
            compat::Slice<contracts::Point2> field,outline;
            for (std::size_t i=0;i<packed.size();i+=2) field.append(contracts::Point2{packed[i],packed[i+1]});
            for (auto p : points) {
                const auto d=controls_detail::gridSample(field,xs,ys,controls_detail::gridLocal(p,f,det));
                outline.append(contracts::Point2{p[0]+f[0]*d[0]+f[1]*d[1],p[1]+f[3]*d[0]+f[4]*d[1]});
            }
            silhouettes.append(objectEvidence({{stringLiteralEvidence("part"),id},{stringLiteralEvidence("key"),
                indexNative(key,"key")},{stringLiteralEvidence("outline"),contracts::ngRigPointsJson(outline)}}));
        }
    }
    plan.silhouettes=silhouettes;
    return plan;
}
Json applyRearCap(const RearCapPlan& plan, Task task) {
    contracts::ngRigCheckpoint(task);
    return plan.silhouettes;
}
}
