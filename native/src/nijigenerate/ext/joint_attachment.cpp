#include "joint_attachment.hpp"
#include "nodes/exdepthbone_node.hpp"
#include <nijigenerate/core/math/homogeneous.hpp>
#include <nijigenerate/core/math/source_matrix_inverse.hpp>
#include <puppet.hpp>
#include <stdexcept>
#include <vector>

namespace nijigenerate::ext {
namespace {
using Node = nicxlive::core::nodes::Node;
using Points = nicxlive::core::common::Vec2Array;
using Matrix = nicxlive::core::math::Mat4;
constexpr auto extension = "nijigenerate.depth.joint-attachment.v1";
const char attachmentTag{};

bool install(const std::shared_ptr<nicxlive::core::Puppet>& puppet, const JointAttachment& link) {
    const auto rig = std::dynamic_pointer_cast<nodes::ExDepthRigRoot>(puppet->findNodeById(link.rig));
    const auto origin = puppet->findNodeById(link.origin);
    if (!rig || !origin || origin == rig || origin->parentPtr() != puppet->root) return false;
    const auto joint = std::dynamic_pointer_cast<nodes::ExDepthBone>(puppet->findNode(rig,link.joint));
    if (!joint) return false;

    // Interpolating independent translation keys cannot reproduce a chain of
    // rotations. Project the composed Node origin once, before the face grids
    // run. The skin already has its own joint weights and welded boundaries.
    Node::FilterHook hook;
    hook.tag = reinterpret_cast<std::uintptr_t>(&attachmentTag);
    hook.func = [source=std::weak_ptr(joint)](const std::shared_ptr<Node>& target,
            Points rest, Points offset, Matrix* parent) -> std::tuple<Points,Matrix*,bool> {
        const auto bone = source.lock();
        if (!bone || !parent || !bone->parentPtr() || !target->puppetRef() ||
            target->puppetRef() != bone->puppetRef() || rest.size() != 1 || offset.size() != 1) return {};
        const auto toParent = core::math::source_matrix::inverse(*parent) * bone->transform().matrix();
        const auto p = core::math::ngTransformHomogeneousPoint(toParent,{0,0,0});
        if (!std::isfinite(p.x) || !std::isfinite(p.y)) return {};
        offset.set(0,{p.x-rest.xAt(0),p.y-rest.yAt(0)});
        return {offset,nullptr,false};
    };
    auto& filters = origin->preProcessFilters;
    const auto old = std::find_if(filters.begin(),filters.end(),[&](const auto& f) { return f.tag == hook.tag; });
    if (old == filters.end()) filters.push_back(hook);
    else *old = hook;
    puppet->requestFullRenderRebuild();
    return true;
}
} // namespace

void ngBindJointAttachment(const std::shared_ptr<nicxlive::core::Puppet>& puppet, const JointAttachment& link) {
    if (!install(puppet,link)) throw std::runtime_error("Invalid projected joint attachment");
    // Keep the baked keys for consumers without a depth rig. Only the three
    // semantic associations are persisted in the extension, as little-endian UUIDs.
    std::vector<std::uint8_t> bytes;
    for (const auto id : {link.rig,link.joint,link.origin})
        for (unsigned n=0;n<32;n+=8) bytes.push_back(static_cast<std::uint8_t>(id>>n));
    puppet->extData[extension] = std::move(bytes);
}

void ngRestoreJointAttachment(const std::shared_ptr<nicxlive::core::Puppet>& puppet) {
    const auto entry = puppet->extData.find(extension);
    if (entry == puppet->extData.end()) return;
    const auto& bytes = entry->second;
    if (bytes.size() != 12) return;
    const auto id = [&](std::size_t pos) {
        std::uint32_t value{};
        for (unsigned i=0;i<4;++i) value |= std::uint32_t(bytes[4*pos+i]) << (8*i);
        return value;
    };
    install(puppet,{id(0),id(1),id(2)});
}
} // namespace nijigenerate::ext
