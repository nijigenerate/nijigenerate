#include "detail/native_stage.hpp"
#include "native_stage.hpp"
#include "detail/evidence.hpp"
#include <nijigenerate/project.hpp>
#include <nijigenerate/commands/node/node_commands.hpp>
#include <nodes/projectable.hpp>

namespace nijigenerate::autorig::deterministic::native_detail {
using namespace evidence::detail;
namespace {
bool sameTransform(const nicxlive::core::math::Transform& a, const nicxlive::core::math::Transform& b) {
    // Original Transform has structural equality, including its cached matrix.
    if (a.translation.x != b.translation.x || a.translation.y != b.translation.y || a.translation.z != b.translation.z ||
        a.rotation.x != b.rotation.x || a.rotation.y != b.rotation.y || a.rotation.z != b.rotation.z ||
        a.scale.x != b.scale.x || a.scale.y != b.scale.y || a.pixelSnap != b.pixelSnap) return false;
    for (std::size_t row = 0; row < 4; ++row)
        for (std::size_t column = 0; column < 4; ++column)
            if (a.trs.a.a[row][column] != b.trs.a.a[row][column]) return false;
    return true;
}
}
Json prepareSourceGroups(Json state, Task task) {
    using namespace commands::node::node;
    NativeIntegerMap<std::uint32_t, bool> excluded;
    core::settings::SettingsJsonArray removed;
    task->runOnMainThread([&] {
        auto puppet = project::incActivePuppet();
        compat::Slice<NodeRef> hidden;
        const auto collect = [&](auto&& self, NodeRef node) -> void {
            bool disabled = !node->getEnabled();
            if (auto drawable = std::dynamic_pointer_cast<nicxlive::core::nodes::Projectable>(node))
                disabled = disabled || drawable->opacity == 0;
            if (node != puppet->root && disabled) { hidden.append(node); return; }
            for (auto childRange = node->childrenList(); auto child : childRange) self(self,child);
        };
        const auto record = [&](auto&& self, NodeRef node) -> void {
            excluded[node->getUUID()]=true;
            for (auto childRange = node->childrenList(); auto child : childRange) self(self,child);
        };
        collect(collect,puppet->root);
        for (auto node : hidden) {
            record(record,node);
            removed.append(objectEvidence({{stringLiteralEvidence("uuid"), node->getUUID()}, {stringLiteralEvidence("name"), node->getName()}}));
        }
        if (!hidden.empty()) commandSource(
            [&] {
                return createNativeObject<DeleteNodeCommand>(true);
            },
            [&] {
                return editorContext(hidden);
            });
    });
    core::settings::SettingsJsonArray materials, groups;
    for (auto material : state.sourceIndexValue("materials").sourceArrayValue())
        if (!excluded.contains(uuid(material.sourceIndexValue("uuid")))) materials.append(material);
    for (auto group : state.sourceIndexValue("groups").sourceArrayValue())
        if (!excluded.contains(uuid(group.sourceIndexValue("uuid")))) groups.append(group);
    state.sourceIndexAssignSlot(compat::RetainedString::fromStaticLiteral("materials")) = Json(materials); state.sourceIndexAssignSlot(compat::RetainedString::fromStaticLiteral("groups")) = Json(groups);
    state.sourceIndexAssignSlot(compat::RetainedString::fromStaticLiteral("excluded_hidden_sources")) = Json(removed);
    auto sourceGroups = state.sourceObjectRef().if_contains("groups");
    core::settings::SettingsJsonArray prepared;
    if (!sourceGroups) return state;
    // Hold the shared array descriptor, not a pointer into an object that may grow.
    const auto originalGroups = sourceGroups->as_array();
    for (auto group : originalGroups) {
        ngRigCheckpoint(task);
        bool hasMaterial = false, onlyEyes = true, onlyMouth = true;
        for (auto material : state.sourceIndexValue("materials").sourceArrayValue()) {
            if (!material.sourceIndexValue("active").as_bool()) continue;
            auto ancestors = material.sourceObjectRef().if_contains("ancestor_ids");
            if (!ancestors) continue;
            bool belongs = false;
            for (auto ancestor : ancestors->as_array()) if (ancestor == group.sourceIndexValue("uuid")) belongs = true;
            if (!belongs) continue;
            hasMaterial = true;
            auto feature = stringGet(material, "feature");
            bool eye = false;
            for (std::string_view candidate : {"sclera", "iris", "upper", "lower", "corner", "fold", "brow"})
                if (candidate == feature) eye = true;
            onlyEyes = onlyEyes && eye; onlyMouth = onlyMouth && feature.starts_with("mouth");
        }
        // The feature stage meshes this existing projection surface in place.
        // Converting it to Composite would make that stage add a second pass.
        auto desired = hasMaterial && (onlyEyes || onlyMouth) ?
            compat::RetainedString::fromStaticLiteral("DynamicComposite") :
            get(group, "clipping_surface", false).as_bool() ? compat::RetainedString::fromStaticLiteral("Composite") :
                compat::RetainedString::fromStaticLiteral("Node");
        task->runOnMainThread([&] {
            auto node = project::incActivePuppet()->findNodeById(uuid(group.sourceIndexValue("uuid")));
            enforceNative(node && compat::ngRequireObject(node->parentPtr())->getUUID() == uuid(group.sourceIndexValue("parent")),
                "Source group hierarchy changed",602);
            const auto isSurface = [](std::string_view type) {
                return type == "Composite" || type == "DynamicComposite";
            };
            if (node->typeId() == "Composite")
                desired = compat::RetainedString::fromStaticLiteral("Composite");
            // Ordinary source folders preserve ordering and transforms. Their
            // Parts get a shared semantic grid during build.
            if (desired.view() == "Node" && node->typeId() == "GridDeformer")
                desired = compat::RetainedString::fromStaticLiteral("GridDeformer");
            // Source groups are visited parent first. Keep the outer render
            // surface and retain the inner group as a transform-only node.
            if (isSurface(desired.view()) || isSurface(node->typeId().view())) {
                for (auto parent = node->parentPtr(); parent; parent = parent->parentPtr()) {
                    if (!isSurface(parent->typeId().view())) continue;
                    desired = compat::RetainedString::fromStaticLiteral("Node");
                    break;
                }
            }
            const auto before = node->localTransform;
            NativeVector<std::uint32_t> children;
            for (auto childRange = node->childrenList(); auto child : childRange) children.push_back(child->getUUID());
            if (node->typeId().view() != desired.view()) {
                node = createSourceNode(
                    [&] {
                        return createNativeObject<ConvertToCommandT<true>>(desired);
                    },
                    [&] {
                        return editorContext({node});
                    });
            }
            enforceNative(compat::ngRequireObject(node)->getUUID() == uuid(group.sourceIndexValue("uuid")) &&
                compat::ngRequireObject(node->parentPtr())->getUUID() == uuid(group.sourceIndexValue("parent")) &&
                sameTransform(node->localTransform,before),"Source group conversion changed identity or transform",611);
            NativeVector<std::uint32_t> after;
            for (auto childRange = node->childrenList(); auto child : childRange) after.push_back(child->getUUID());
            enforceNative(children == after,"Source group conversion changed child order",614);
        });
        prepared.append(objectEvidence({{stringLiteralEvidence("uuid"), group.sourceIndexValue("uuid")},
            {stringLiteralEvidence("type"),core::settings::SettingsString(desired)}, {stringLiteralEvidence("active"), hasMaterial},
            {stringLiteralEvidence("feature"), hasMaterial && onlyEyes ? "eye" : hasMaterial && onlyMouth ? "mouth" : ""}}));
    }
    state.sourceIndexAssignSlot(compat::RetainedString::fromStaticLiteral("prepared_groups")) = Json(prepared);
    return state;
}
}
