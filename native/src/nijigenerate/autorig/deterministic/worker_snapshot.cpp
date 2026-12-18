#include <nodes/projectable.hpp>
#include <render/shared_deform_buffer.hpp>
#include <render/common.hpp>
#include "detail/worker_snapshot.hpp"
#include "detail/native_stage.hpp"
#include "native_state.hpp"
#include <nijigenerate/api/mcp/task/task.hpp>
#include <nijigenerate/autorig/worker_model.hpp>
#include <nijigenerate/project.hpp>
#include <nijigenerate/ext/package.hpp>
#include <nijigenerate/io/project_reader.hpp>
#include <nijigenerate/io/project_writer.hpp>
#include <nijigenerate/io/imagefmt/writer.hpp>
#include <nodes/initialization.hpp>
#include <nodes/drawable.hpp>
#include <timing.hpp>
#include <texture_binding.hpp>
#include <algorithm>
#include <chrono>
#include <stdexcept>

namespace nijigenerate::autorig {
namespace {
using namespace deterministic::native_detail;
using Slots = decltype(nicxlive::core::Puppet::textureSlots);
struct Workspace {
    PuppetRef source;
    Slots slots;
    Slots cpuSlots;
    std::vector<std::uint8_t> images;
    framework::Text session;
};
thread_local Workspace workspace;

PuppetRef loadModel(std::string_view json, const Workspace& resources) {
    using namespace nicxlive::core;
    fmt::inpModeFlag() = true;
    inBeginTextureLoading();
    struct EndPass { ~EndPass() { inEndTextureLoading<false>(); } } pass;
    const auto& slots = resources.cpuSlots;
    for (const auto& texture : slots) inBindLoadedTexture(texture);
    auto copy = ::nijigenerate::io::project_reader::ngLoadProjectJson<ext::ExPuppet>(json);
    copy->textureSlots = slots.duplicate();
    copy->extData = resources.source->extData;
    copy->enableDrivers = false;
    copy->root->build();
    return copy;
}

void word(std::vector<std::uint8_t>& data, std::uint32_t n) {
    for (int shift = 24; shift >= 0; shift -= 8) data.push_back(static_cast<std::uint8_t>(n >> shift));
}

// Only the Vulkan readback needs the graphics thread. Bound each group and
// encode on the worker. AutoRig edits geometry, never the source pixels.
void cacheImages(Task task, const Slots& slots) {
    using namespace nicxlive::core;
    Slots cpuSlots;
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
            // A texture handle is backend-specific. Keep the worker's CPU copy
            // for geometry reads and use the original GPU slots on publication.
            cpuSlots.push_back(Texture::createSource(data, texture->width(), texture->height(),
                texture->channels(), texture->channels(), false, false));
            auto image = imagefmt::writeImageMemory(imagefmt::tga, texture->width(), texture->height(),
                std::span<const std::uint8_t>(data.data(), data.size()), texture->channels());
            word(images, static_cast<std::uint32_t>(image.length));
            images.push_back(1);
            if (image.length) images.insert(images.end(), image.buffer.data(), image.buffer.data() + image.length);
        }
    }
    workspace.cpuSlots = std::move(cpuSlots);
    workspace.images = std::move(images);
    workspace.slots = slots.duplicate();
}
}

namespace deterministic::native_detail {
void beginRigModel(Task task, compat::RetainedString json) {
    if (!rigWorker || workerModelActive) return;
    PuppetRef source;
    Slots slots;
    task->runOnMainThread([&] {
        source = project::incActivePuppet();
        slots = source->textureSlots.duplicate();
    });
    workspace.source = std::move(source);
    workspace.session = task->sessionId();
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
    project::ngAttachRigProject(loadModel(json.view(), workspace));
    workerModelActive = true;
}

void restoreRigModel(compat::ConstSlice<std::uint8_t> model) {
    if (model.size() < 12) throw std::runtime_error("Missing AutoRig checkpoint header");
    std::size_t size = 0;
    for (std::size_t i = 8; i < 12; ++i) size = (size << 8) | model[i];
    if (size > model.size() - 12) throw std::runtime_error("Truncated AutoRig checkpoint");
    workerModelActive = false;
    project::incActiveProject()->puppet = loadModel({reinterpret_cast<const char*>(model.data() + 12), size}, workspace);
    workerModelActive = true;
}

compat::Slice<std::uint8_t> rigSnapshot(Task task, compat::RetainedString* signature) {
    if (!rigWorker) {
        compat::Slice<std::uint8_t> result;
        task->runOnMainThread([&] {
            auto puppet = project::incActivePuppet();
            result = compat::Slice<std::uint8_t>(io::ngWriteProjectPuppetMemory(*puppet));
            if (signature) *signature = captureEditorSignatureInput(puppet);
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
        json = captureEditorSignatureInput(puppet);
        slots = puppet->textureSlots.duplicate();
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
    const auto& expected = workerModelActive ? workspace.cpuSlots : workspace.slots;
    if (workspace.images.empty() || !std::equal(slots.begin(), slots.end(), expected.begin(), expected.end())) {
        if (workerModelActive) throw std::runtime_error("AutoRig changed the source texture set");
        cacheImages(task, slots);
    }
    if (signature) *signature = json;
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

void ngPublishRigModel() {
    if (!workerModelActive) return;
    namespace rt = nicxlive::core;
    namespace buffers = rt::render;
    using Drawable = rt::nodes::Drawable;
    auto result = project::incActivePuppet();
    std::vector<std::shared_ptr<Drawable>> drawables;
    const auto detach = [&](auto&& self, const auto& node) -> void {
        if (auto d = std::dynamic_pointer_cast<Drawable>(node)) {
            if (auto composite = std::dynamic_pointer_cast<rt::nodes::Projectable>(d)) {
                composite->textures = {};
                composite->stencil.reset();
                composite->offscreenSurface.reset();
                composite->initialized = false;
                composite->hasValidOffscreenContent = false;
            } else if (auto part = std::dynamic_pointer_cast<rt::nodes::Part>(d)) {
                for (auto& texture : part->textures) {
                    if (!texture) continue;
                    const auto& slots = workspace.cpuSlots;
                    auto found = std::find(slots.begin(), slots.end(), texture);
                    if (found == slots.end()) throw std::runtime_error("Unknown AutoRig texture");
                    texture = workspace.slots[static_cast<std::size_t>(found - slots.begin())];
                }
            }
            // Keep the backing storage alive until the GUI registers its own
            // buffers. No worker callback may touch these arrays after this.
            buffers::sharedDeformUnregister(d->deformation);
            buffers::sharedVertexUnregister(d->mesh->vertices);
            buffers::sharedUvUnregister(d->mesh->uvs);
            d->drawableBackend.reset();
            d->ibo = 0;
            drawables.push_back(std::move(d));
        }
        for (const auto& child : node->childrenList()) self(self, child);
    };
    detach(detach, result->root);
    result->textureSlots = workspace.slots.duplicate();
    result->requestFullRenderRebuild();
    workerModelActive = false;
    auto session = workspace.session;
    auto signature = deterministic::native_detail::liveRigSignatures[session];
    api::mcp::task::ngRunInMainThread<void>(api::mcp::task::Action{
        [source = workspace.source, result, &drawables, session, signature] {
            const auto backend = rt::getCurrentRenderBackend();
            result->setRenderBackend(backend);
            for (auto& d : drawables) {
                buffers::sharedDeformRegister(d->deformation, &d->deformOffset);
                buffers::sharedVertexRegister(d->mesh->vertices, &d->vertexOffset);
                buffers::sharedUvRegister(d->mesh->uvs, &d->uvOffset);
                backend->createDrawableBuffers(d->ibo);
                d->drawableBackend = backend;
                d->updateIndices();
            }
            project::ngPublishRigPuppet(source, result);
            deterministic::native_detail::liveRigSignatures[session] = signature;
        }});
}
}
