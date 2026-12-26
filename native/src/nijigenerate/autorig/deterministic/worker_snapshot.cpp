#include "detail/worker_snapshot.hpp"
#include "detail/native_stage.hpp"
#include "native_signature.hpp"
#include "native_state.hpp"
#include <nijigenerate/api/mcp/task/task.hpp>
#include <nijigenerate/api/mcp/resource_listing.hpp>
#include <nijigenerate/autorig/worker_model.hpp>
#include <nijigenerate/core/actionstack.hpp>
#include <nijigenerate/project.hpp>
#include <nijigenerate/ext/package.hpp>
#include <nijigenerate/io/project_writer.hpp>
#include <nijigenerate/io/imagefmt/writer.hpp>
#include <fmt/fmt.hpp>
#include <nodes/initialization.hpp>
#include <serde_json.hpp>
#include <timing.hpp>
#include <algorithm>
#include <chrono>
#include <stdexcept>

namespace nijigenerate::autorig {
namespace {
using namespace deterministic::native_detail;
using Slots = decltype(nicxlive::core::Puppet::textureSlots);
struct Workspace {
    Slots slots;
    std::vector<std::uint8_t> images;
    framework::Text session;
    std::shared_ptr<nicxlive::core::Puppet> original;
    compat::RetainedString initialJson;
    bool committed = false;
};
thread_local Workspace workspace;

// Only restoration, undo and the INX checkpoint need the on-disk encoding.
compat::RetainedString projectJson(const PuppetRef& puppet) {
    auto writer = createNativeObject<nicxlive::core::serde::TypedJsonWriter>();
    writer->serializeValue(puppet);
    writer->flush();
    const auto& encoded = writer->str();
    return compat::RetainedString::retainedView(writer, encoded.data(), encoded.size());
}

void word(std::vector<std::uint8_t>& data, std::uint32_t n) {
    for (int shift = 24; shift >= 0; shift -= 8) data.push_back(static_cast<std::uint8_t>(n >> shift));
}

// Only the Vulkan readback needs the graphics thread. Bound each group and
// encode on the worker. AutoRig edits geometry, never the source pixels.
void cacheImages(Task task, const Slots& slots) {
    using namespace nicxlive::core;
    std::vector<std::uint8_t> images;
    images.insert(images.end(), fmt::TEX_SECTION.begin(), fmt::TEX_SECTION.end());
    word(images, static_cast<std::uint32_t>(slots.size()));
    for (std::size_t first = 0; first < slots.size();) {
        deterministic::contracts::ngRigCheckpoint(task);
        std::vector<SourceTextureBytes> pixels;
        task->runOnMainThread([&] {
            const auto start = std::chrono::steady_clock::now();
            do {
                pixels.push_back(slots[first + pixels.size()]->getSourceTextureData());
            } while (first + pixels.size() < slots.size() && pixels.size() < 12 &&
                std::chrono::steady_clock::now() - start < std::chrono::milliseconds(6));
        });
        for (const auto& data : pixels) {
            auto texture = slots[first++];
            auto image = imagefmt::writeImageMemory(imagefmt::tga, texture->width(), texture->height(),
                std::span<const std::uint8_t>(data.data(), data.size()), texture->channels());
            word(images, static_cast<std::uint32_t>(image.length));
            images.push_back(1);
            if (image.length) images.insert(images.end(), image.buffer.data(), image.buffer.data() + image.length);
        }
    }
    workspace.images = std::move(images);
    workspace.slots = slots;
}
}

namespace deterministic::native_detail {
void beginRigModel(Task task) {
    if (!rigWorker || workerModelActive) return;

    // Older actions may hold aliases into the current nodes and parameters.
    // Preserve that graph only when there is history to replay against it.
    std::shared_ptr<project::Project> active;
    compat::RetainedString json;
    bool preserveOriginal = false;
    task->runOnMainThread([&] {
        active = project::incActiveProject();
        if (modelOnWorker) throw std::logic_error("AutoRig already owns the editor model");
        json = projectJson(active->puppet);
        preserveOriginal = core::actionstack::incActionCanUndo() || core::actionstack::incActionCanRedo() ||
            core::actionstack::ngActionStackGroupDepth() != 0 || core::actionstack::ngActionStackLevel() != 0;
        rigViewBounds = active->puppet->getCombinedBounds();
        api::mcp::resource_listing::ngRefreshRigResources();
        modelOnWorker = true;
    });
    workspace.committed = false;
    workspace.session = task->sessionId();
    const auto& slots = active->puppet->textureSlots;
    if (workspace.images.empty() || !std::equal(slots.begin(), slots.end(),
            workspace.slots.begin(), workspace.slots.end())) cacheImages(task, slots);
    namespace nodes = nicxlive::core::nodes;
    // Resetting a deformation calls resetDrivers(), which queries the local
    // clock even with animation disabled. Never call ImGui::GetTime here.
    nicxlive::core::inSetTimingFunc([] { return 0.0; });
    nodes::inSetUpdateBounds(true);
    nodes::Node::inInitNodesSource();
    nodes::inInitPart();
    nodes::inInitMask();
    nodes::inInitComposite();
    nodes::inInitMeshGroup();
    nodes::inInitDComposite();
    nodes::inInitGridDeformer();
    nodes::inInitPathDeformer();
    ext::incInitExt();
    core::actionstack::ngInitRigActionStack();
    project::ngAttachRigProject(std::move(active));
    if (preserveOriginal) {
        auto working = project::ngLoadRigJson(json.view());
        workspace.original = project::incActivePuppet();
        api::mcp::task::ngRunInMainThread<void>(api::mcp::task::Action{[&] {
            project::ngActivateRigPuppet(std::move(working));
        }});
    } else {
        workspace.initialJson = std::move(json);
    }
    workerModelActive = true;
}

void commitRigStage() {
    // The frame queue takes a fixed batch. Return ownership for one read-only
    // frame between stages, then reclaim it before the next mutation.
    api::mcp::task::ngRunInMainThread<void>(api::mcp::task::Action{[] {
        api::mcp::resource_listing::ngRefreshRigResources();
        modelOnWorker = false;
    }});
    api::mcp::task::ngRunInMainThread<void>(api::mcp::task::Action{[] {
        modelOnWorker = true;
    }});
    workspace.committed = true;
}

void restoreRigModel(compat::ConstSlice<std::uint8_t> model) {
    if (model.size() < 12) throw std::runtime_error("Missing AutoRig checkpoint header");
    std::size_t size = 0;
    for (std::size_t i = 8; i < 12; ++i) size = (size << 8) | model[i];
    if (size > model.size() - 12) throw std::runtime_error("Truncated AutoRig checkpoint");
    const auto json = std::string_view(reinterpret_cast<const char*>(model.data() + 12), size);
    auto restored = project::ngLoadRigJson(json);
    api::mcp::task::ngRunInMainThread<void>(api::mcp::task::Action{[&] {
        project::ngActivateRigPuppet(std::move(restored));
        api::mcp::resource_listing::ngRefreshRigResources();
    }});
}

compat::Slice<std::uint8_t> rigSnapshot(Task task, std::vector<std::uint8_t>* signature) {
    if (!rigWorker) {
        compat::Slice<std::uint8_t> result;
        task->runOnMainThread([&] {
            auto puppet = project::incActivePuppet();
            writeCheckpoint([&](auto& writer) {
                result = compat::Slice<std::uint8_t>(io::ngWriteProjectPuppetMemory(*puppet, writer));
            }, signature);
        });
        return result;
    }
    Slots slots;
    compat::RetainedString json;
    std::vector<std::uint8_t> extensions;
    task->runOnMainThread([&] {
        const auto puppet = project::incActivePuppet();
        nicxlive::core::fmt::inpModeFlag() = true;
        puppet->meta->version_ = "v1.0.0-alpha1-102-g478654d";
        writeCheckpoint([&](auto& writer) {
            writer.serializeValue(puppet);
            writer.flush();
            json = compat::RetainedString(std::move(writer).takeString());
        }, signature);
        slots = puppet->textureSlots;
        if (!puppet->extData.empty()) {
            const auto& tag = nicxlive::core::fmt::EXT_SECTION;
            extensions.insert(extensions.end(), tag.begin(), tag.end());
            word(extensions, static_cast<std::uint32_t>(puppet->extData.size()));
            for (const auto& entry : puppet->extData) {
                const auto name = entry.first.view();
                word(extensions, static_cast<std::uint32_t>(name.size()));
                extensions.insert(extensions.end(), name.begin(), name.end());
                const auto payload = entry.second;
                word(extensions, static_cast<std::uint32_t>(payload.size()));
                if (!payload.empty()) extensions.insert(extensions.end(), payload.begin(), payload.end());
            }
        }
    });
    const auto& expected = workspace.slots;
    if (workspace.images.empty() || !std::equal(slots.begin(), slots.end(), expected.begin(), expected.end())) {
        if (workerModelActive) throw std::runtime_error("AutoRig changed the source texture set");
        cacheImages(task, slots);
    }
    const auto& magic = nicxlive::core::fmt::MAGIC_BYTES;
    std::vector<std::uint8_t> result;
    result.reserve(12 + json.size() + workspace.images.size() + extensions.size());
    result.insert(result.end(), magic.begin(), magic.end());
    word(result, static_cast<std::uint32_t>(json.size()));
    result.insert(result.end(), json.view().begin(), json.view().end());
    result.insert(result.end(), workspace.images.begin(), workspace.images.end());
    result.insert(result.end(), extensions.begin(), extensions.end());
    return compat::Slice<std::uint8_t>(std::move(result));
}
}


void ngFinishRigEdit() {
    if (!workerModelActive) return;
    auto session = workspace.session;
    auto& signatures = deterministic::native_detail::liveRigSignatures;
    auto signature = signatures[session];
    workerModelActive = false;
    api::mcp::task::ngRunInMainThread<void>(api::mcp::task::Action{
        [session, signature, before = std::move(workspace.original), initial = std::move(workspace.initialJson),
         committed = workspace.committed]() mutable {
            modelOnWorker = false;
            api::mcp::resource_listing::ngClearRigResources();
            if (committed) project::ngRecordRigEdit(std::move(before), std::move(initial));
            else if (before) project::ngActivateRigPuppet(std::move(before));
            if (!signature.empty()) deterministic::native_detail::liveRigSignatures[session] = signature;
        }});
}
}
