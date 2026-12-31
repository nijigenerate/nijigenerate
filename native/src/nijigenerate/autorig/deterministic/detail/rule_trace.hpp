#pragma once
#include "native_stage.hpp"
#include "../review.hpp"
#include <nijigenerate/compat/json_stringify.hpp>
#include <nijigenerate/project.hpp>

namespace nijigenerate::autorig::deterministic::native_detail {
// Save the evidence in the same transaction as the model. The viewer joins
// the stage records to the saved graph using node and parameter UUIDs.
inline void recordRuleStage(Json& state, compat::RetainedStringSlice name, const Json& changes, Task task) {
    using evidence::detail::get;
    using Array=core::settings::SettingsJsonArray;
    using Object=core::settings::SettingsJsonObject;
    const auto stage=name.view();
    Json row=Object{};
    assignNative(row,"stage",core::settings::SettingsString(name));
    const auto select=[](const Json& input,std::initializer_list<std::string_view> keys) {
        Json item=Object{};
        for (const auto key : keys) if (const auto* value=input.sourceObjectRef().if_contains(key))
            assignNative(item,compat::RetainedString::fromStaticView(key),*value);
        return item;
    };
    // Parameter changes can contain the bindings of unrelated targets.
    // Keep both sides of the delta so the reader can exclude unchanged keys.
    Array delta;
    for (const auto& item : changes.sourceArrayValue())
        delta.append(select(item,{"id","change","before","after"}));
    assignNative(row,"changes",delta);
    const auto copy=[&](std::string_view key) {
        if (const auto* value=state.sourceObjectRef().if_contains(key))
            assignNative(row,compat::RetainedString::fromStaticView(key),*value);
    };
    if (stage=="mesh-parts") {
        copy("part_mesh_generation");
        copy("unmeshed_parts");
    }
    if (stage=="build-native-rig" || stage=="observe-model") {
        Array materials,targets;
        for (const auto& m : get(state,"materials",Array{}).sourceArrayValue())
            materials.append(select(m,{"uuid","role","owner","active","static","feature","semantic_source",
                "chart","side_hint","side_override","support_part","hair_root_cover","receiver"}));
        for (const auto& t : get(state,"targets",Array{}).sourceArrayValue())
            targets.append(select(t,{"part","grid","role","owner","side","chart","grid_dynamic","domain_id"}));
        assignNative(row,"materials",materials);
        assignNative(row,"targets",targets);
        if (const auto* fitted=state.sourceObjectRef().if_contains("fitted_body_depth"))
            assignNative(row,"fit",select(*fitted,{"grids","unavailable","unavailable_contours",
                "side_hair_in_front_of_torso"}));
    }
    if (stage=="weld-shoulders") {
        Array seams;
        for (std::string_view key : {"shoulder_pairs","surface_pairs"})
            for (const auto& p : get(state,key,Array{}).sourceArrayValue()) {
                auto entry=select(p,{"source","target","status","weight","kind","paired_vertices",
                    "shared_join","sleeve_join","same_grid_contact","layer_join","refined_vertices",
                    "shoulder_plane","outer_rim"});
                if (key=="shoulder_pairs") {
                    assignNative(entry,"kind","shoulder");
                    assignNative(entry,"scope","part");
                }
                seams.append(entry);
            }
        assignNative(row,"seams",seams);
    }
    if (stage=="bake-depth-angles") {
        copy("grid_operations");
        copy("part_operations");
        copy("body_contour_corrections");
    }
    if (stage=="apply-secondary-physics") {
        copy("physics_identities");
    }
    auto history=get(state,"rule_history",Array{}).sourceArrayValue().duplicate();
    history.append(row);
    assignNative(state,"rule_history",history);
    const auto encoded=compat::ngJsonStringify(Json(history));
    const auto text=encoded.view();
    std::vector<std::uint8_t> bytes(text.begin(),text.end());
    task->runOnMainThread([&] {
        project::incActivePuppet()->extData["nijigenerate.autorig.rules.v1"]=std::move(bytes);
    });
}
} // namespace nijigenerate::autorig::deterministic::native_detail
