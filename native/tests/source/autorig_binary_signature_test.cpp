#include <nijigenerate/autorig/deterministic/native_signature.hpp>
#include <serde_json.hpp>
#include <array>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string_view>

using nicxlive::core::serde::TypedJsonWriter;
using nijigenerate::autorig::deterministic::native_detail::captureAuthoredState;
using nijigenerate::autorig::deterministic::native_detail::writeCheckpoint;

namespace {
void require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

struct Model {
    bool reverse = false;
    bool resized = true;
    float generated = 1.f;
    float authored = 2.f;
    std::array<float, 2> offsets = {4.f, 5.f};
    std::string_view name = "x";

    void write(TypedJsonWriter& w) const {
        const auto root = w.structBegin();
        const auto params = [&] {
            w.putKey("param");
            const auto param = w.structBegin();
            w.putField("values", offsets);
            w.putField("name", name);
            w.structEnd(param);
        };
        if (reverse) params();
        w.putKey("nodes");
        const auto parent = w.structBegin();
        if (reverse) w.putField("mesh", authored);
        w.putKey("children");
        const auto children = w.listBegin();
        w.elemBegin();
        const auto nested = w.structBegin();
        if (reverse) w.putField("auto_resized", resized);
        w.putField("mesh", generated);
        if (!reverse) w.putField("auto_resized", resized);
        w.structEnd(nested);
        w.listEnd(children);
        if (!reverse) w.putField("mesh", authored);
        w.structEnd(parent);
        if (!reverse) params();
        w.structEnd(root);
    }
    auto capture() const {
        return captureAuthoredState([&](auto& w) { write(w); });
    }
};
}

int main() {
    Model model;
    const auto original = model.capture();
    require(!original.empty(), "Empty model signature");
    model.reverse = true;
    require(original == model.capture(), "Map iteration order changed the signature");
    model.generated += 1;
    require(original == model.capture(), "Included an auto-resized child mesh");
    model.resized = false;
    const auto manual = model.capture();
    require(manual != original, "Ignored explicit resize flag");
    model.generated += 1;
    require(manual != model.capture(), "Missed a manually resized child mesh");
    model = {};
    model.authored += 1;
    require(original != model.capture(), "Missed an authored parent mesh");
    model = {};
    std::swap(model.offsets[0], model.offsets[1]);
    require(original != model.capture(), "Missed changed array order");
    model = {};
    model.offsets[1] = std::nextafter(model.offsets[1], 6.f);
    require(original != model.capture(), "Missed a one-bit deformation edit");
    model = {};
    model.name = std::string_view("x\0", 2);
    require(original != model.capture(), "Truncated an embedded NUL");
    const auto scalar = [](auto v) { return captureAuthoredState([&](auto& w) { w.putValue(v); }); };
    require(scalar(0.f) != scalar(-0.f) && scalar(0.f) != scalar(0.) &&
            scalar(false) != scalar(nullptr) && scalar(1) != scalar(true), "Conflated primitive types");
    TypedJsonWriter json;
    Model{}.write(json);
    require(json.str() == R"({"nodes":{"children":[{"mesh":1.0,"auto_resized":true}],"mesh":2.0},)"
            R"("param":{"values":[4.0,5.0],"name":"x"}})",
            "The default INX JSON writer changed");
    const auto write = [](TypedJsonWriter& w) {
        const auto root = w.structBegin();
        w.putField("escaped\"key", "text\n");
        w.putKey("model");
        Model{}.write(w);
        w.putField("values", std::array{1e-25, 2e24, -0.0});
        w.putField("signed", -1234);
        w.putField("unsigned", 4321u);
        w.putField("empty", nullptr);
        w.structEnd(root);
    };
    TypedJsonWriter reference;
    write(reference);
    std::vector<std::uint8_t> signature;
    unsigned visits = 0;
    const auto checkpoint = [&](TypedJsonWriter& w) {
        ++visits;
        write(w);
        require(w.str() == reference.str(), "Checkpoint JSON changed");
    };
    writeCheckpoint(checkpoint, &signature);
    require(visits == 1 && signature == captureAuthoredState(write), "Checkpoint signature mismatch");
    writeCheckpoint(checkpoint, nullptr);
    require(visits == 2, "More than one traversal per checkpoint");
    writeCheckpoint([](auto& w) { Model{}.write(w); }, &signature);
    require(signature == original, "Checkpoint included auto-resized geometry");
    std::cout << "Binary signature checks passed\n";
}
