#include <nijigenerate/api/mcp/task/task.hpp>
#include <nijigenerate/backend/renderer.hpp>
#include <nijigenerate/core/actionstack.hpp>
#include <nijigenerate/core/thread_context.hpp>
#include <nijigenerate/io/imagefmt/writer.hpp>
#include <nijigenerate/io/project_reader.hpp>
#include <nodes/drawable.hpp>
#include <nodes/part.hpp>
#include <nodes/projectable.hpp>
#include <nodes/simple_physics_driver.hpp>
#include <runtime_state.hpp>
#include <timing.hpp>
#include <boost/json.hpp>
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

namespace {
namespace json = boost::json;
namespace ng = nijigenerate;
namespace rt = nicxlive::core;
using Puppet = ng::ext::ExPuppet;
using Drawable = rt::nodes::Drawable;
using Vec3 = rt::math::Vec3;
using Path = std::filesystem::path;

json::value load(const Path& path) {
    std::ifstream input(path);
    if (!input) throw std::runtime_error("Cannot read " + path.string());
    std::ostringstream buffer;
    buffer << input.rdbuf();
    return json::parse(buffer.str());
}

auto node(Puppet& model, const json::value& id) {
    auto result = model.findNodeById(json::value_to<uint32_t>(id));
    if (!result) throw std::runtime_error("Unknown node " + json::serialize(id));
    return result;
}

auto drawable(Puppet& model, const json::value& id) {
    auto result = std::dynamic_pointer_cast<Drawable>(node(model, id));
    if (!result) throw std::runtime_error("Not a drawable: " + json::serialize(id));
    return result;
}

Vec3 vertex(Drawable& part, size_t index) {
    auto points = part.meshOverlayPoints();
    if (index >= points.size()) throw std::runtime_error("Review vertex outside mesh");
    auto p = points.at(index);
    return part.meshOverlayMatrix().transformPoint({p.x, p.y, 0});
}

// Refresh offscreen surfaces once after the first pose and its child geometry
// have settled. The first captured frame must use that evaluated pose too.
void refreshComposites(const std::shared_ptr<rt::nodes::Node>& root) {
    for (const auto& child : root->childrenList()) refreshComposites(child);
    if (auto layer=std::dynamic_pointer_cast<rt::nodes::Projectable>(root))
        layer->notifyChange(layer, rt::nodes::NotifyReason::AttributeChanged);
}

void measure(Puppet& model, const json::array& eyes, const Path& out) {
    auto bounds = model.getCombinedBounds<true>();
    json::array centers;
    for (auto& id : eyes) {
        auto part = drawable(model, id);
        auto count = part->meshOverlayPoints().size();
        if (!count) throw std::runtime_error("Empty eye reference mesh");
        double x = 0, y = 0;
        for (size_t i = 0; i < count; ++i) {
            auto p = vertex(*part, i);
            x += p.x;
            y += p.y;
        }
        centers.emplace_back(json::array{x / count, y / count});
    }
    std::ofstream file(out / "framing.json");
    file << json::object{{"bounds", {bounds[0], bounds[1], bounds[2], bounds[3]}}, {"eyes", centers}};
    if (!file) throw std::runtime_error("Cannot write framing");
}

struct Seam {
    std::shared_ptr<Drawable> a, b;
    size_t i, j;
};

struct Wire {
    std::shared_ptr<rt::nodes::Node> frame;
    std::vector<Vec3> points;
};

void drawWire(const Wire& wire, const rt::math::Camera& camera, int size,
              std::vector<uint8_t>& pixels) {
    const auto transform = wire.frame->transform().matrix();
    auto project = [&](Vec3 point) {
        auto p = transform.transformPoint(point);
        return rt::math::Vec2{(p.x + camera.position.x) * camera.scale.x + size * .5f,
                              (p.y + camera.position.y) * camera.scale.y + size * .5f};
    };
    for (size_t j = 0; j < wire.points.size(); j += 2) {
        auto a = project(wire.points[j]), b = project(wire.points[j + 1]);
        const bool steep = std::abs(b.y - a.y) > std::abs(b.x - a.x);
        if (steep) { std::swap(a.x, a.y); std::swap(b.x, b.y); }
        if (a.x > b.x) std::swap(a, b);
        const auto start = std::max(0.f, std::round(a.x));
        const auto end = std::min(float(size - 1), std::round(b.x));
        if (!(start <= end)) continue;
        for (int x = int(start); x <= int(end); ++x) {
            const auto t = b.x == a.x ? 0.f : std::clamp((x - a.x) / (b.x - a.x), 0.f, 1.f);
            const auto center = std::round(a.y + t * (b.y - a.y));
            if (!(center >= -1 && center <= size)) continue;
            for (int y = std::max(0, int(center)-1); y <= std::min(size-1, int(center)+1); ++y) {
                const size_t k = 4 * (steep ? x * size + y : y * size + x);
                pixels[k] = 30; pixels[k+1] = 245; pixels[k+2] = 240; pixels[k+3] = 255;
            }
        }
    }
}

void capture(Puppet& model, const json::object& plan, const Path& out, double& clock) {
    const int size = json::value_to<int>(plan.at("size")), fps = json::value_to<int>(plan.at("fps"));
    if (size <= 0 || fps <= 0) throw std::runtime_error("Invalid viewport or frame rate");
    rt::inSetViewport(size, size);
    const auto* transparent = plan.if_contains("transparent_background");
    if (transparent && transparent->as_bool()) rt::inSetClearColor(0.f, 0.f, 0.f, 0.f);
    else rt::inSetClearColor(.40f, .39f, .41f, 1.f);
    auto& camera = rt::inGetCamera();
    std::vector<std::shared_ptr<rt::param::Parameter>> controls;
    for (auto& name : plan.at("parameters").as_array()) {
        auto p = model.findParameterByName(json::value_to<std::string>(name));
        if (!p) throw std::runtime_error("Missing motion parameter " + json::serialize(name));
        controls.push_back(p);
    }
    for (auto& id : plan.at("hide").as_array()) {
        auto part = std::dynamic_pointer_cast<rt::nodes::Part>(node(model, id));
        if (!part) throw std::runtime_error("Hide expects a Part");
        part->opacity = 0.f;
    }
    // A diagnostic matte preserves native alpha, masks, deformation and draw order.
    if (const auto* labels = plan.if_contains("surface_matte")) {
        for (bool foreground : {false, true}) {
            const float value = foreground ? 1.f : 0.f;
            for (const auto& id : labels->at(foreground ? "white" : "black").as_array()) {
                auto part = std::dynamic_pointer_cast<rt::nodes::Part>(node(model, id));
                if (!part || part->blendMode != rt::nodes::BlendMode::Normal)
                    throw std::runtime_error("surface_matte expects ordinary painted surfaces");
                part->screenTint = {value, value, value};
                part->tint = {value, value, value};
            }
        }
    }
    // Counterfactual captures change this in-memory puppet only.
    if (auto muted = plan.if_contains("mute_physics")) {
        for (const auto& id : muted->as_array()) {
            auto driver = std::dynamic_pointer_cast<rt::nodes::SimplePhysicsDriver>(node(model, id));
            if (!driver) throw std::runtime_error("mute_physics expects SimplePhysics");
            driver->outputScale = {0.f, 0.f};
        }
    }
    if (auto hidden = plan.if_contains("disable_parts")) {
        for (const auto& id : hidden->as_array()) {
            auto part = std::dynamic_pointer_cast<rt::nodes::Part>(node(model, id));
            if (!part) throw std::runtime_error("disable_parts expects Part");
            part->setEnabled(false);
        }
    }
    std::vector<Seam> seams;
    for (auto& spec : plan.at("seams").as_array()) {
        auto& v = spec.as_array();
        seams.push_back({drawable(model, v.at(0)), drawable(model, v.at(2)),
                         json::value_to<size_t>(v.at(1)), json::value_to<size_t>(v.at(3))});
    }
    std::vector<Wire> wires;
    for (auto& spec : plan.at("wires").as_array()) {
        Wire wire{node(model, spec.at("node")), {}};
        for (auto& v : spec.at("points").as_array()) {
            wire.points.push_back({v.at(0).to_number<float>(), v.at(1).to_number<float>(), v.at(2).to_number<float>()});
        }
        if (wire.points.empty() || wire.points.size() % 2) throw std::runtime_error("Wire expects line pairs");
        wires.push_back(std::move(wire));
    }
    std::vector<std::shared_ptr<Drawable>> tracedDrawables;
    std::ofstream vertexTrace;
    if (const auto* ids = plan.if_contains("trace_meshes")) {
        for (const auto& id : ids->as_array()) tracedDrawables.push_back(drawable(model, id));
        vertexTrace.open(out / "meshes.csv");
        vertexTrace << "frame,node,vertex,x,y\n";
        if (!vertexTrace) throw std::runtime_error("Cannot open mesh trace");
    }
    std::ofstream trace(out / "seams.csv");
    trace << "frame,seconds,pair,gap_px\n";
    std::vector<std::shared_ptr<rt::param::Parameter>> tracedParameters;
    std::ofstream parameterTrace;
    if (const auto* ids = plan.if_contains("trace_parameters")) {
        for (const auto& id : ids->as_array()) {
            auto parameter = model.findParameter(json::value_to<uint32_t>(id));
            if (!parameter) throw std::runtime_error("Unknown trace parameter " + json::serialize(id));
            tracedParameters.push_back(parameter);
        }
        parameterTrace.open(out / "parameters.csv");
        parameterTrace << "frame,parameter,value_x,value_y,applied_x,applied_y\n";
        if (!parameterTrace) throw std::runtime_error("Cannot open parameter trace");
    }
    auto& frames = plan.at("frames").as_array();
    std::vector<uint8_t> pixels(rt::inViewportDataLength());
    model.enableDrivers = true;
    model.resetDrivers();
    for (int i = -fps; i < static_cast<int>(frames.size()); ++i) {
        auto& frame = frames.at(std::max(0, i)).as_array();
        if (frame.size() != 1 + controls.size() * 2) throw std::runtime_error("Invalid motion frame");
        auto& cam = plan.at("cameras").at(json::value_to<size_t>(frame.at(0)));
        float zoom = cam.at(2).to_number<float>();
        camera.position = {-cam.at(0).to_number<float>(), -cam.at(1).to_number<float>()};
        camera.scale = {zoom, zoom};
        for (size_t j = 0; j < controls.size(); ++j) {
            controls[j]->value = {frame[1 + 2*j].to_number<float>(), frame[2 + 2*j].to_number<float>()};
        }
        clock = double(i + fps + 1) / fps;
        rt::inUpdate();
        rt::inBeginScene();
        model.update();
        if (i==-1) refreshComposites(model.root);
        model.draw();
        rt::inEndScene();
        if (i < 0) continue;
        for (const auto& part : tracedDrawables) {
            const auto points = part->meshOverlayPoints();
            const auto matrix = part->meshOverlayMatrix();
            for (size_t j = 0; j < points.size(); ++j) {
                const auto& p = points.at(j);
                const auto world = matrix.transformPoint({p.x, p.y, 0});
                vertexTrace << i << ',' << part->getUUID() << ',' << j << ',' << world.x << ',' << world.y << '\n';
            }
        }
        if (vertexTrace.is_open() && !vertexTrace) throw std::runtime_error("Cannot write mesh trace");
        for (const auto& p : tracedParameters) {
            parameterTrace << i << ',' << p->getUUID() << ',' << p->value.x << ',' << p->value.y
                           << ',' << p->latestInternal.x << ',' << p->latestInternal.y << '\n';
        }
        if (parameterTrace.is_open() && !parameterTrace) throw std::runtime_error("Cannot write parameter trace");
        for (size_t k = 0; k < seams.size(); ++k) {
            auto& pair = seams[k];
            auto a = vertex(*pair.a, pair.i), b = vertex(*pair.b, pair.j);
            trace << i << ',' << double(i)/fps << ',' << k << ',' << std::hypot(a.x-b.x, a.y-b.y)*zoom << '\n';
        }
        rt::inDumpViewport(pixels);
        for (const auto& wire : wires) drawWire(wire, camera, size, pixels);
        auto png = ng::io::imagefmt::writeImageMemory(ng::io::imagefmt::png, size, size,
                                                      {pixels.data(), pixels.size()}, 4);
        if (png.error != ng::io::imagefmt::Error::none) throw std::runtime_error("PNG encoding failed");
        std::ofstream file(out / (std::to_string(i) + ".png"), std::ios::binary);
        file.write(reinterpret_cast<const char*>(png.buffer.data()), png.length);
        std::free(png.buffer.detach());
        if (!file || !trace) throw std::runtime_error("Cannot write capture");
    }
}
}

int main(int argc, char** argv) {
    if (argc != 4) {
        std::cerr << "Usage: nijigenerate_rig_review_capture MODEL.inx PLAN.json OUTPUT_DIRECTORY\n";
        return 2;
    }
    try {
        auto plan = load(argv[2]);
        Path out(argv[3]);
        std::filesystem::create_directories(out);
        ng::core::thread_context::ngRegisterMainThread();
        ng::api::mcp::task::ngMcpInitTask();
        rt::nodes::inSetUpdateBounds(true);
        ng::core::actionstack::incActionInit();
        ng::backend::ngInitializeRenderer(nullptr);
        double clock = 0;
        rt::inInit([&clock] { return clock; });
        ng::ext::incInitExt();
        auto model = ng::io::project_reader::ngLoadProjectPuppet<Puppet>(ng::compat::RetainedString(argv[1]));
        if (!model) throw std::runtime_error("Cannot load review model");
        model->root->build();
        model->update();
        if (auto eyes = plan.as_object().if_contains("eyes")) measure(*model, eyes->as_array(), out);
        else capture(*model, plan.as_object(), out, clock);
        return 0;
    } catch (const ng::compat::ThrowableException& e) {
        std::cerr << e.what() << '\n';
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
    }
    return 1;
}
