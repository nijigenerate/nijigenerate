#include "controls.hpp"
#include "cheek_options.hpp"
#include "detail/head_template_data.hpp"
#include "detail/head_surface_ridge.hpp"
#include "detail/face_silhouette.hpp"
#include "controls_numeric.hpp"
#include "controls_skin.hpp"
#include "controls_projection.hpp"
#include "observation.hpp"
#include "registered.hpp"
#include <nijigenerate/compat/throwable.hpp>
#include <common/resource_key_map.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <ranges>
#include <span>
#include <string_view>
#include <vector>

namespace nijigenerate::autorig::deterministic::controls {
namespace {
using Json = core::settings::SettingsJsonValue;
using Array = core::settings::SettingsJsonArray;
using Object = core::settings::SettingsJsonObject;
using Point2 = contracts::Point2;
using Point3 = contracts::Point3;
using controls_detail::Frame;
using controls_detail::SkinProfile;
using controls_detail::sourceControlIndex;
using controls_detail::readControlMap;
template<class T> using Slice = compat::Slice<T>;
struct ControlUuidHash {
    std::size_t operator()(std::uint64_t value) const noexcept {
        // Source integral hashing folds high bits only when wider than size_t.
        if constexpr (sizeof(std::size_t) == 4)
            return static_cast<std::size_t>(value ^ (value >> 32));
        return static_cast<std::size_t>(value);
    }
};
using ControlUuidMap = nicxlive::core::common::ResourceKeyMap<std::uint64_t, Json,
    ControlUuidHash, std::equal_to<std::uint64_t>>;
Json read(Json value, std::string_view key) { return value.sourceIndexValue(key); }
Json record(std::initializer_list<std::pair<const char*, Json>> values) {
    Object result;
    for (const auto& [key, value] : values) result[key] = value;
    return Json(result);
}
template<class T> Json array(Slice<T> values) {
    Array result;
    for (const auto value : values) result.append(Json(value));
    return Json(result);
}
Json point(Point2 p) { return Json(Array{Json(p[0]), Json(p[1])}); }
template<std::size_t N>
void enforce(bool condition, const char (&message)[N], std::size_t line) {
    if (!condition) throw compat::ThrowableException(contracts::detail::copyContractMessage(std::string_view(message,N-1)),
        compat::RetainedString::fromStaticLiteral("source/nijigenerate/autorig/deterministic/controls.d"), line);
}
double curve(Slice<double> axis, Slice<double> values, double x) {
    return controls_detail::curveSample(std::span<const double>(axis.data(), axis.size()),
        std::span<const double>(values.data(), values.size()), x);
}
double square(double value) { return value * value; }

double smootherStep(double value) {
    const double t = std::clamp(value, 0., 1.);
    return t*t*t*(t*(6*t - 15) + 10);
}

// Suppress staircase noise from the alpha contour without moving the chin tip
// or averaging across the two sides of an asymmetric face.
void smoothSilhouette(SkinProfile& profile, double radius) {
    for (auto* edge : {&profile.left, &profile.right}) {
        const auto source = edge->duplicate();
        for (std::size_t i = 1; i + 1 < source.size(); ++i) {
            const auto first = std::lower_bound(profile.y.begin(), profile.y.end(), profile.y[i] - radius);
            const auto last = std::upper_bound(first, profile.y.end(), profile.y[i] + radius);
            double sum = 0, weight = 0;
            for (auto row = first; row != last; ++row) {
                const double k = square(std::max(0., 1. - square((*row-profile.y[i])/radius)));
                sum += k * source[static_cast<std::size_t>(row-profile.y.begin())];
                weight += k;
            }
            const double taper = smootherStep(std::min(profile.y[i]-profile.y[0],
                profile.y[profile.y.size()-1]-profile.y[i])/radius);
            (*edge)[i] = std::lerp(source[i], sum/weight, taper);
        }
    }
}

// Measure the inward turn from cheek to jaw in the neutral skin silhouette.
// A rounded jaw can have a broad turn, so require a localized peak as well
// as agreement at two scales.
std::optional<double> jawAngleRow(const SkinProfile& profile, int side, double step) {
    const auto& edge = side < 0 ? profile.left : profile.right;
    const double chin = profile.y[profile.y.size()-1];
    const double span = chin-profile.temple;
    const double window = std::max(4.*step,.08*span);
    const auto turn = [&](double y, double w) {
        const double before = curve(profile.y,edge,y-w);
        const double at = curve(profile.y,edge,y);
        const double after = curve(profile.y,edge,y+w);
        return -side*(std::atan2(after-at,w)-std::atan2(at-before,w));
    };
    const double start = std::max(profile.eye+window,profile.temple+2.*window);
    const double end = chin-2.*window;
    std::optional<double> best;
    double bestTurn = .20;
    for (const double y : profile.y) {
        if (y < start || y > end) continue;
        const double local = turn(y,window);
        if (local <= bestTurn || turn(y,2.*window) <= local ||
            local-std::max(turn(y-window,window),turn(y+window,window)) < .055) continue;
        best = y;
        bestTurn = local;
    }
    return best;
}

} // namespace

static Json compileCheekCorrections(Json state, Json program,
    const std::shared_ptr<framework::AutoRigTaskContext>& context,
    bool measureReference) {
    Array operations, observations;
    if (contracts::ngRigString(state, compat::RetainedString::fromStaticLiteral("kind"),
            compat::RetainedString::fromStaticLiteral("humanoid")).view() != "humanoid")
        return record({{"applicable", Json(false)}, {"operations", Json(operations)}});
    const auto options = contracts::ngRigGet(state, compat::RetainedString::fromStaticLiteral("options"), Json(Object{}));
    const auto baseBlendOption = compat::RetainedString::fromStaticLiteral(jawRidgeBlendOption);
    const double baseJawRidgeBlend = contracts::ngRigNumber(
        contracts::ngRigGet(options, baseBlendOption, Json(defaultJawRidgeBlend)));
    const double upwardJawRidgeBlend = contracts::ngRigNumber(contracts::ngRigGet(options,
        compat::RetainedString::fromStaticLiteral(upwardJawRidgeBlendOption),
        contracts::ngRigGet(options, baseBlendOption, Json(defaultUpwardJawRidgeBlend))));
    enforce(baseJawRidgeBlend >= 0. && baseJawRidgeBlend <= 1.,
        "jaw_ridge_blend must be between 0 and 1", __LINE__);
    enforce(upwardJawRidgeBlend >= 0. && upwardJawRidgeBlend <= 1.,
        "upward_jaw_ridge_blend must be between 0 and 1", __LINE__);
    const auto keys = read(state, "native_head_keys").as_array();
    enforce(contracts::ngRigDigest(Json(keys)).view() == read(state, "depth_angle_program_sha256").as_string().view(),
        "Native head bake ownership mismatch", 626);
    ControlUuidMap materials, targets;
    for (const auto material : read(state, "materials").as_array())
        materials[contracts::ngRigUnsigned(read(material, "uuid"))] = material;
    std::uint64_t skin = 0;
    std::size_t greatest = 0;
    for (const auto target : read(state, "targets").as_array()) {
        const auto id = contracts::ngRigUnsigned(read(target, "part")); targets[id] = target;
        if (read(readControlMap(materials, id, 632), "role").as_string().view() != "face") continue;
        std::size_t count = 0;
        const auto runs = read(readControlMap(materials, id, 633), "alpha_runs_32").as_array();
        for (std::size_t i = 1; i < runs.size(); i += 2) count += contracts::ngRigUnsigned(runs[i]);
        if (count > greatest) { greatest = count; skin = id; }
    }
    enforce(greatest > 0, "Cheek correction needs observed face skin", 637);
    skin = contracts::ngRigUnsigned(read(read(program, "hierarchy"), "face_origin"));
    enforce(targets.contains(skin) && read(readControlMap(materials, skin, 639), "role").as_string().view() == "face",
        "Cheek correction needs the hierarchy face origin", 639);
    Slice<Frame> eyes;
    Frame mouthFrame;
    bool hasMouth = false;
    auto geometry = contracts::ngRigGet(state, compat::RetainedString::fromStaticLiteral("control_geometry"),
        read(state, "controls"));
    for (const auto mechanism : read(geometry, "mechanisms").as_array()) {
        const auto name = read(mechanism, "name").as_string();
        if (name.view().ends_with("::Blink")) {
            const auto curves = read(mechanism, "contact_curves");
            Frame eye;
            eye.origin = contracts::ngRigPoint(read(curves, "frame_origin"));
            eye.tangent = contracts::ngRigPoint(read(curves, "frame_tangent"));
            eye.normal = Point2{-eye.tangent[1], eye.tangent[0]};
            const auto axis = contracts::ngRigNumbers(read(curves, "tangent"));
            eye.width = axis[axis.size() - 1] - axis[0]; eyes.append(eye);
        }
        if (name.view() == "Mouth::Open") {
            const auto source = read(mechanism, "source_frame");
            mouthFrame.origin = contracts::ngRigPoint(read(source, "origin"));
            mouthFrame.tangent = contracts::ngRigPoint(read(source, "tangent"));
            mouthFrame.width = contracts::ngRigNumber(read(source, "width")); hasMouth = true;
        }
    }
    enforce(!eyes.empty() && hasMouth, "Cheek correction needs observed eye and mouth anchors", 655);
    SkinProfile profile;
    for (const auto eye : eyes) {
        profile.frame.origin[0] += eye.origin[0] / eyes.size(); profile.frame.origin[1] += eye.origin[1] / eyes.size();
    }
    profile.frame.tangent = eyes.size() >= 2 ? Point2{eyes[eyes.size() - 1].origin[0] - eyes[0].origin[0],
        eyes[eyes.size() - 1].origin[1] - eyes[0].origin[1]} : eyes[0].tangent;
    const double length = std::sqrt(square(profile.frame.tangent[0]) + square(profile.frame.tangent[1]));
    enforce(length > 0, "Degenerate cheek feature frame", 660);
    for (auto& value : profile.frame.tangent) value /= length;
    if (profile.frame.tangent[0] < 0) for (auto& value : profile.frame.tangent) value *= -1;
    profile.frame.normal = Point2{-profile.frame.tangent[1], profile.frame.tangent[0]};
    const auto contour = observation::ngRigAlphaContour(readControlMap(materials, skin, 663), context);
    auto cloud = contracts::ngRigPoints(read(contour, "points"));
    Slice<Point2> local;
    double minimumY = std::numeric_limits<double>::infinity(), maximumY = -std::numeric_limits<double>::infinity();
    for (const auto p : cloud) {
        const auto q = profile.frame.local(p); local.append(q);
        minimumY = std::min(minimumY, q[1]); maximumY = std::max(maximumY, q[1]);
    }
    const double step = contracts::ngRigNumber(read(contour, "pixel_step"));
    const std::size_t count = sourceControlIndex(std::round((maximumY - minimumY) / step)) + 1;
    Slice<double> left, right;
    left.resize(count, std::numeric_limits<double>::infinity());
    right.resize(count, -std::numeric_limits<double>::infinity());
    for (const auto p : local) {
        const auto bin = std::min(count - 1, sourceControlIndex(std::round((p[1] - minimumY) / step)));
        left[bin] = std::min(left[bin], p[0]); right[bin] = std::max(right[bin], p[0]);
    }
    for (std::size_t i = 0; i < count; ++i) if (right[i] > left[i]) {
        profile.y.append(minimumY + i * step); profile.left.append(left[i]); profile.right.append(right[i]);
    }
    enforce(profile.y.size() >= 2, "Unresolved face skin sections", 677);
    profile.eyeSpan = Point2{std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()};
    profile.mouthSpan = Point2{std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()};
    for (const auto eye : eyes) for (const int sign : {-1, 1}) {
        const Point2 p{eye.origin[0] + sign * eye.tangent[0] * eye.width / 2,
            eye.origin[1] + sign * eye.tangent[1] * eye.width / 2};
        const auto q = profile.frame.local(p); profile.eye += q[1] / (eyes.size() * 2);
        profile.eyeSpan[0] = std::min(profile.eyeSpan[0], q[0]); profile.eyeSpan[1] = std::max(profile.eyeSpan[1], q[0]);
    }
    for (const int sign : {-1, 1}) {
        const Point2 p{mouthFrame.origin[0] + sign * mouthFrame.tangent[0] * mouthFrame.width / 2,
            mouthFrame.origin[1] + sign * mouthFrame.tangent[1] * mouthFrame.width / 2};
        const auto q = profile.frame.local(p); profile.mouth += q[1] / 2;
        profile.mouthSpan[0] = std::min(profile.mouthSpan[0], q[0]); profile.mouthSpan[1] = std::max(profile.mouthSpan[1], q[0]);
    }
    profile.temple = std::numeric_limits<double>::infinity();
    Slice<Point2> anchors;
    anchors.resize(1);
    anchors[0] = contracts::ngRigPoint(read(readControlMap(targets, skin, 691), "origin"));
    const auto facial = registered::ngRigFacialLandmarks(state);
    for (const auto& [name, anchor] : facial) anchors.append(anchor);
    for (const auto& [id, material] : materials) {
        const auto feature = contracts::ngRigString(material, compat::RetainedString::fromStaticLiteral("feature"),
            compat::RetainedString::fromStaticLiteral(""));
        if (!targets.contains(id)) continue;
        const auto kind = feature.view();
        if (kind == "brow" || kind == "corner" || kind == "fold" || kind == "iris" || kind == "lower" ||
            kind == "sclera" || kind == "upper" || kind == "mouth")
            anchors.append(contracts::ngRigPoint(read(readControlMap(targets, id, 698), "origin")));
        if (kind == "brow" || kind == "upper") for (const auto p : contracts::ngRigPoints(read(material, "cloud")))
            profile.temple = std::min(profile.temple, profile.frame.local(p)[1]);
    }
    enforce(profile.temple < profile.eye && profile.eye < profile.mouth && profile.mouth < profile.y[profile.y.size() - 1],
        "Observed temple, eye, mouth and chin order is unresolved", 702);
    const auto fittedSurface=program.sourceObjectRef().if_contains("head_fitted_surface");
    std::vector<Point3> fittedMesh;
    std::array<std::vector<Point3>,2> lowerSections;
    std::array<std::array<Point3,4>,2> fittedJoints{};
    if (fittedSurface) {
        const auto points = [](Json value) {
            std::vector<Point3> result;
            for (const auto& p : value.sourceArrayValue()) {
                const auto coordinates=contracts::ngRigNumbers(p);
                if (coordinates.size()!=3) return std::vector<Point3>{};
                result.push_back({coordinates[0],coordinates[1],coordinates[2]});
            }
            return result;
        };
        const auto joint = [&](const char* key) {
            const auto p=contracts::ngRigNumbers(read(*fittedSurface,key));
            return Point3{p[0],p[1],p[2]};
        };
        fittedMesh=points(read(*fittedSurface,"points"));
        if (const auto left=fittedSurface->sourceObjectRef().if_contains("left_lower_section")) {
            lowerSections={points(*left),points(read(*fittedSurface,"right_lower_section"))};
        }
        fittedJoints={{{joint("left_upper"),joint("left_ear"),joint("left_jaw"),joint("chin")},
            {joint("right_upper"),joint("right_ear"),joint("right_jaw"),joint("chin")}}};
        if (fittedMesh.size()==head_surface::rowCount*head_surface_reference::columns)
            profile.temple=profile.y[0];
    }
    const std::array paintedEdges{profile.left.duplicate(), profile.right.duplicate()};
    smoothSilhouette(profile, std::max(2*step, (profile.mouth-profile.eye)/6));
    auto skinTarget = readControlMap(targets, skin, 704);
    auto skinWorld = contracts::ngRigPoints(read(skinTarget, "world"));
    auto skinLocal = contracts::ngRigPoints(read(read(skinTarget, "mapping"), "vertices"));
    auto skinTriangles = read(read(skinTarget, "mapping"), "triangles");
    struct ContourSample {
        Point2 section;
        std::array<std::size_t, 3> vertices{};
        Point3 weights{};
        bool mapped = false;
    };
    std::array<std::vector<ContourSample>, 2> contourSamples, paintedContours;
    for (std::size_t sideIndex = 0; sideIndex < contourSamples.size(); ++sideIndex) {
        const auto& edge = sideIndex == 0 ? profile.left : profile.right;
        for (std::size_t i = 0; i < profile.y.size(); ++i) {
            contourSamples[sideIndex].push_back({{edge[i], profile.y[i]}});
            paintedContours[sideIndex].push_back({{paintedEdges[sideIndex][i], profile.y[i]}});
        }
    }
    const double chin = profile.y[profile.y.size()-1];
    const std::array jawRows{jawAngleRow(profile,-1,step),jawAngleRow(profile,1,step)};
    const Point2 chinTip{std::midpoint(profile.left[profile.left.size()-1],
        profile.right[profile.right.size()-1]), chin};
    const auto toRoot = [&](Point2 p) {
        return Point2{profile.frame.origin[0]+p[0]*profile.frame.tangent[0]+p[1]*profile.frame.normal[0],
                      profile.frame.origin[1]+p[0]*profile.frame.tangent[1]+p[1]*profile.frame.normal[1]};
    };
    // Feature Parts retain their own bindings. Keep skin fixed under the
    // interior features, but let it follow the ridge where a feature's
    // artwork reaches the cheek boundary.
    Slice<Point2> interiorAnchors;
    for (const auto anchor : anchors) {
        const auto p = profile.frame.local(anchor);
        const double middle = profile.midline(p[1]);
        const auto& sideEdge = p[0] < middle ? profile.left : profile.right;
        const double width = std::abs(curve(profile.y,sideEdge,p[1])-middle);
        if (std::abs(p[0]-middle) <= .62*width)
            interiorAnchors.append(anchor);
    }
    anchors = interiorAnchors;
    anchors.append(toRoot(chinTip));
    anchors.append(toRoot({curve(profile.y,profile.left,profile.temple),profile.temple}));
    anchors.append(toRoot({curve(profile.y,profile.right,profile.temple),profile.temple}));
    const auto originalCount = skinWorld.size();
    if (measureReference) {
        // Evaluate the original correction with its original contour sampling.
        // The temporary triangles are used only for that evaluation. The
        // reference is used when computing the outline and hair corrections.
        using Triangle = std::array<std::size_t,3>;
        std::vector<Triangle> samplingTriangles;
        for (const auto& triangle : skinTriangles.as_array()) {
            const auto ids = contracts::ngRigNumbers(triangle);
            samplingTriangles.push_back({sourceControlIndex(ids[0]),sourceControlIndex(ids[1]),sourceControlIndex(ids[2])});
        }
        skinWorld = skinWorld.duplicate();
        skinLocal = skinLocal.duplicate();
        const auto splitSamplingTriangle = [&](Point2 section) {
            const Point2 world = toRoot(section);
            for (std::size_t i=0;i<samplingTriangles.size();++i) {
                const auto triangle = samplingTriangles[i];
                const auto weights = controls_detail::barycentric(world,skinWorld[triangle[0]],
                    skinWorld[triangle[1]],skinWorld[triangle[2]]);
                // An edge shared by two triangles needs a different split.
                if (!(weights[0]>1e-5 && weights[1]>1e-5 && weights[2]>1e-5)) continue;
                Point2 local{0.,0.};
                for (std::size_t j=0;j<3;++j)
                    for (std::size_t axis=0;axis<2;++axis) {
                        local[axis] += weights[j]*skinLocal[triangle[j]][axis];
                    }
                const auto vertex = skinWorld.size();
                if (vertex >= std::numeric_limits<std::uint16_t>::max()) return;
                skinWorld.append(world);
                skinLocal.append(local);
                samplingTriangles[i] = {triangle[0],triangle[1],vertex};
                samplingTriangles.push_back({triangle[1],triangle[2],vertex});
                samplingTriangles.push_back({triangle[2],triangle[0],vertex});
                break;
            }
        };
        if (read(read(skinTarget,"mapping"),"uv").sourceArrayValue().size() == originalCount) {
            for (const auto& outline : contourSamples)
                for (const auto& sample : outline)
                    if (sample.section[1]>profile.temple && sample.section[1]<chin)
                        splitSamplingTriangle(sample.section);
            for (std::size_t i=0; i<contourSamples.size(); ++i)
                for (const double y : {profile.temple,chin,jawRows[i].value_or(std::midpoint(profile.temple,chin))}) {
                    const auto& curveSide = i == 0 ? profile.left : profile.right;
                    splitSamplingTriangle({curve(profile.y,curveSide,y),y});
                }
            splitSamplingTriangle(chinTip);
        }
        Array samplingIndices;
        for (const auto& t : samplingTriangles)
            samplingIndices.append(Json(Array{Json(t[0]),Json(t[1]),Json(t[2])}));
        skinTriangles = Json(samplingIndices);
    }
    Slice<bool> pinned; pinned.resize(skinWorld.size(), false);
    struct AnchorConstraint {
        std::array<std::size_t, 3> vertices;
        Point3 weights;
    };
    Slice<AnchorConstraint> anchorConstraints;
    for (const auto triangle : skinTriangles.as_array()) {
        auto indices = contracts::ngRigNumbers(triangle);
        const auto a = skinLocal[sourceControlIndex(indices[0])], b = skinLocal[sourceControlIndex(indices[1])],
            c = skinLocal[sourceControlIndex(indices[2])];
        if (std::abs((b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0])) < 1e-10) continue;
        const std::array vertices{sourceControlIndex(indices[0]), sourceControlIndex(indices[1]),
            sourceControlIndex(indices[2])};
        const auto first = profile.frame.local(skinWorld[vertices[0]]);
        const auto second = profile.frame.local(skinWorld[vertices[1]]);
        const auto third = profile.frame.local(skinWorld[vertices[2]]);
        const double lower = std::min({first[1],second[1],third[1]});
        const double upper = std::max({first[1],second[1],third[1]});
        auto row = std::lower_bound(profile.y.begin(),profile.y.end(),lower-1e-7);
        for (; row != profile.y.end() && *row <= upper+1e-7; ++row) {
            for (auto* pair : {&contourSamples,&paintedContours}) for (auto& edge : *pair) {
                auto& sample = edge[static_cast<std::size_t>(row-profile.y.begin())];
                if (sample.mapped) continue;
                const auto weights = controls_detail::barycentric(sample.section,first,second,third);
                if (!(weights[0]>=-1e-7 && weights[1]>=-1e-7 && weights[2]>=-1e-7)) continue;
                sample.vertices = vertices;
                sample.weights = weights;
                sample.mapped = true;
            }
        }
        for (const auto anchor : anchors) {
            const auto weights = controls_detail::barycentric(anchor, skinWorld[sourceControlIndex(indices[0])],
                skinWorld[sourceControlIndex(indices[1])], skinWorld[sourceControlIndex(indices[2])]);
            if (weights[0] >= -1e-7 && weights[1] >= -1e-7 && weights[2] >= -1e-7) {
                anchorConstraints.append(AnchorConstraint{{sourceControlIndex(indices[0]),
                    sourceControlIndex(indices[1]), sourceControlIndex(indices[2])}, weights});
                for (std::size_t j = 0; j < 3; ++j)
                    if (weights[j] > 1 - 1e-7) pinned[sourceControlIndex(indices[j])] = true;
            }
        }
    }
    for (std::size_t i = 0; i < skinWorld.size(); ++i) {
        const auto p = profile.frame.local(skinWorld[i]);
        const double middle = profile.midline(p[1]);
        const double radius = (curve(profile.y, profile.right, p[1]) -
            curve(profile.y, profile.left, p[1])) / 2.;
        // The chin position is fixed by its interpolated anchor. Pinning its
        // neighboring vertices as well can lock an entire lower triangle.
        const bool underChin = p[1] > std::lerp(profile.mouth,chin,.55);
        if (p[1] <= profile.temple || (!underChin && std::abs(p[0] - middle) <= .22 * radius))
            pinned[i] = true;
    }
    // Use the painted neck boundary in the same root coordinates as the face.
    std::array<std::map<long, double>, 2> neckEdges;
    for (const auto& [id, material] : materials) {
        if (!targets.contains(id) || read(material,"role").as_string().view() != "neck") continue;
        const auto neckContour = observation::ngRigAlphaContour(material, context);
        for (const auto p : contracts::ngRigPoints(read(neckContour,"points"))) {
            const long row = std::lround(p[1]/step);
            for (std::size_t sideIndex=0; sideIndex<neckEdges.size(); ++sideIndex) {
                auto [it, inserted] = neckEdges[sideIndex].try_emplace(row,p[0]);
                if (!inserted) it->second = sideIndex == 0 ? std::min(it->second,p[0]) : std::max(it->second,p[0]);
            }
        }
    }
    struct EarRoot {
        Json target;
        Point2 attachment{};
        double score = std::numeric_limits<double>::infinity();
        std::uint64_t id = 0;
    };
    std::array<EarRoot, 2> earsBySide;
    const double faceHeight = chin-profile.temple;
    for (const auto& [id, material] : materials) {
        if (!targets.contains(id) || read(material,"role").as_string().view() != "ear") continue;
        const auto bounds = contracts::ngRigNumbers(read(material,"bounds"));
        const auto center = profile.frame.local({std::midpoint(bounds[0],bounds[2]),
                                                 std::midpoint(bounds[1],bounds[3])});
        const double height = bounds[3]-bounds[1];
        // An anatomical ear overlaps the eye-to-jaw band; ears above the
        // brow (including separate decorative inner layers) do not.
        if (center[1] < profile.eye-.12*faceHeight ||
            center[1] > profile.mouth+.10*faceHeight ||
            height < .05*faceHeight || height > .55*faceHeight) continue;
        const int side = center[0] < profile.midline(center[1]) ? -1 : 1;
        const auto sideIndex = side < 0 ? 0 : 1;
        auto& selected = earsBySide[sideIndex];
        const double score = std::abs(center[1]-std::lerp(profile.eye,profile.mouth,.32));
        if (score >= selected.score) continue;
        Slice<Point2> outline;
        for (const auto& sample : contourSamples[sideIndex]) {
            if (sample.section[1] > profile.temple && sample.section[1] < chin)
                outline.append(sample.section);
        }
        Slice<Point2> roots;
        for (const auto section : outline) roots.append(toRoot(section));
        Slice<bool> occupied;
        observation::ngRigAlphaCoverage(material, roots,
            compat::RetainedString::fromStaticLiteral("alpha_runs_32"), &occupied);
        // Choose the middle sampled point of the longest opaque overlap on
        // the frontal face outline. Keep this source point across yaw and pitch.
        std::size_t bestStart = 0, bestLength = 0, runLength = 0;
        for (std::size_t i = 0; i < occupied.size(); ++i) {
            if (i && outline[i][1]-outline[i-1][1] > 1.5*step) runLength = 0;
            runLength = occupied[i] ? runLength+1 : 0;
            if (runLength > bestLength) {
                bestLength = runLength;
                bestStart = i+1-runLength;
            }
        }
        if (bestLength) selected = {targets[id],roots[bestStart+(bestLength-1)/2],score,id};
    }
    struct HairTarget {
        Json target;
        Slice<Point2> vertices;
        std::array<bool,2> adjacent{};
        Slice<Point2> noseEdge;
        double noseClearance = 0.;
    };
    std::vector<HairTarget> hairTargets;
    std::vector<Json> skinOutlines;
    using FaceKeyIndex = std::array<std::size_t,2>;
    struct FaceGrid {
        Slice<double> frame, xs, ys;
        double determinant;
        bool dynamic;
        std::map<FaceKeyIndex,Slice<Point2>> offsets;
    };
    const auto loadFaceGrid = [&](Json target) {
        const auto frame = contracts::ngRigNumbers(read(target,"parent_to_root"));
        FaceGrid grid{frame,contracts::ngRigNumbers(read(target,"xs")),
            contracts::ngRigNumbers(read(target,"ys")),frame[0]*frame[4]-frame[1]*frame[3],
            contracts::ngRigGet(target,compat::RetainedString::fromStaticLiteral("grid_dynamic"),Json(false)).as_bool(),{}};
        for (const auto& key : keys) {
            if (read(key,"grid") != read(target,"grid")) continue;
            const auto index = contracts::ngRigNumbers(read(key,"key"));
            const auto values = contracts::ngRigNumbers(read(key,"offsets"));
            auto& offsets = grid.offsets[{sourceControlIndex(index[0]),sourceControlIndex(index[1])}];
            for (std::size_t i=0; i<values.size(); i+=2)
                offsets.append(Point2{values[i],values[i+1]});
        }
        return grid;
    };
    struct SkinFollower {
        std::uint64_t id;
        Slice<double> rootToLocal;
        FaceGrid grid;
        bool sameGrid;
        std::vector<ContourSample> samples;
        std::array<std::vector<ContourSample>,2> lowerBoundary;
    };
    std::vector<SkinFollower> faceFollowers;
    Array classifiedFaceSurfaces;
    const auto skinMaterial = readControlMap(materials, skin, 704);
    using Triangle = std::array<std::size_t,3>;
    const auto meshIndices = [&](Json triangles) {
        std::vector<Triangle> indices;
        for (const auto& triangle : triangles.as_array()) {
            const auto ids = contracts::ngRigNumbers(triangle);
            indices.push_back({sourceControlIndex(ids[0]),sourceControlIndex(ids[1]),sourceControlIndex(ids[2])});
        }
        return indices;
    };
    const auto skinIndices = meshIndices(skinTriangles);
    const auto surfaceSample = [&](Point2 p, Slice<Point2> vertices, const std::vector<Triangle>& triangles,
            bool extend) {
        ContourSample sample{p};
        double bestDistance = std::numeric_limits<double>::infinity();
        for (const auto& triangle : triangles) {
            const auto a = vertices[triangle[0]], b = vertices[triangle[1]], c = vertices[triangle[2]];
            const auto weights = controls_detail::barycentric(p,a,b,c);
            if (weights[0]>=-1e-7 && weights[1]>=-1e-7 && weights[2]>=-1e-7)
                return ContourSample{p,triangle,weights,true};
            if (!extend) continue;
            for (std::size_t j=0; j<3; ++j) {
                const auto first=vertices[triangle[j]], second=vertices[triangle[(j+1)%3]];
                const Point2 edge{second[0]-first[0],second[1]-first[1]};
                const double length=square(edge[0])+square(edge[1]);
                if (length<=1e-12) continue;
                const double t=std::clamp(((p[0]-first[0])*edge[0]+(p[1]-first[1])*edge[1])/length,0.,1.);
                const double distance=square(p[0]-first[0]-t*edge[0])+square(p[1]-first[1]-t*edge[1]);
                if (distance>=bestDistance) continue;
                Point3 closest{0.,0.,0.};
                closest[j]=1.-t;
                closest[(j+1)%3]=t;
                sample={p,triangle,closest,true};
                bestDistance=distance;
            }
        }
        return sample;
    };
    const double faceWidth = curve(profile.y,profile.right,profile.eye)-
        curve(profile.y,profile.left,profile.eye);
    const double hairBand = .20*(curve(profile.y,profile.right,profile.eye)-
        curve(profile.y,profile.left,profile.eye));
    std::optional<Point2> nose;
    double noseHalfHeight=0.;
    for (const auto& [id, material] : materials) {
        if (!targets.contains(id) || !material.sourceObjectRef().if_contains("feature") ||
            read(material,"feature").as_string().view()!="nose") continue;
        const auto bounds=contracts::ngRigNumbers(read(material,"bounds"));
        nose=profile.frame.local({std::midpoint(bounds[0],bounds[2]),std::midpoint(bounds[1],bounds[3])});
        noseHalfHeight=(bounds[3]-bounds[1])*.5;
        break;
    }
    for (const auto& [id, material] : materials) {
        const auto role = read(material,"role").as_string().view();
        if (!measureReference && role=="face" && !read(material,"static").as_bool())
            classifiedFaceSurfaces.append(Json(id));
        if (!targets.contains(id) || id==skin) continue;
        const bool sameGrid = read(targets[id],"grid")==read(skinTarget,"grid");
        const bool faceShading=role=="face_feature" &&
            contracts::ngRigString(material,compat::RetainedString::fromStaticLiteral("semantic_source"),
                compat::RetainedString::emptyLiteral()).view()=="translucent_face_shading" &&
            contracts::ngRigUnsigned(read(material,"support_part"))==skin;
        if (role=="face" || faceShading) {
            if (measureReference) continue;
            const auto target=targets[id];
            auto grid=loadFaceGrid(target);
            if (grid.offsets.empty()) continue;
            const auto vertices=contracts::ngRigPoints(read(target,"world"));
            SkinFollower follower{id,contracts::ngRigNumbers(read(target,"root_to_local_direction")),
                std::move(grid),sameGrid,{},{}};
            for (const auto world : vertices)
                follower.samples.push_back(surfaceSample(world,skinWorld,skinIndices,true));

            // Exact alpha copies provide no additional silhouette evidence.
            // Nonidentical Parts can still paint part of the visible jaw.
            const bool identical = read(material,"texture_size")==read(skinMaterial,"texture_size") &&
                read(material,"source_root_mapping")==read(skinMaterial,"source_root_mapping") &&
                read(material,"alpha_runs_32")==read(skinMaterial,"alpha_runs_32") &&
                read(material,"alpha_runs_128")==read(skinMaterial,"alpha_runs_128");
            if (!faceShading && !identical && !material.sourceObjectRef().if_contains("receiver")) {
                const auto indices=meshIndices(read(read(target,"mapping"),"triangles"));
                const auto points=contracts::ngRigPoints(read(observation::ngRigAlphaContour(material,context),"points"));
                std::array<std::map<long,Point2>,2> boundary;
                for (const auto world : points) {
                    const auto local=profile.frame.local(world);
                    if (local[1]<profile.mouth || local[1]>chin) continue;
                    const std::size_t side=local[0]<profile.midline(local[1]) ? 0 : 1;
                    const auto& edge=side==0 ? paintedEdges[0] : paintedEdges[1];
                    if (std::abs(local[0]-curve(profile.y,edge,local[1]))>.035*faceWidth) continue;
                    auto [sample,inserted]=boundary[side].try_emplace(std::lround(local[1]/step),local);
                    if (!inserted && (side==0 ? local[0]<sample->second[0] : local[0]>sample->second[0]))
                        sample->second=local;
                }
                for (std::size_t side=0; side<2; ++side)
                    for (const auto& [row,local] : boundary[side]) {
                        auto sample=surfaceSample(toRoot(local),vertices,indices,false);
                        if (sample.mapped) follower.lowerBoundary[side].push_back(sample);
                    }
            }
            faceFollowers.push_back(std::move(follower));
            continue;
        }
        if (sameGrid && role!="hair_front" && role!="hair_side") {
            const auto size = contracts::ngRigNumbers(read(material,"texture_size"));
            const auto runs = read(material,"alpha_runs_32").as_array();
            std::size_t painted = 0;
            for (std::size_t i=1;i<runs.size();i+=2) painted += contracts::ngRigUnsigned(runs[i]);
            if (painted < .15*size[0]*size[1]) {
                const auto points = contracts::ngRigPoints(read(
                    observation::ngRigAlphaContour(material,context),"points"));
                std::size_t matching = 0;
                double first = chin, last = profile.temple;
                for (const auto p : points) {
                    const auto q = profile.frame.local(p);
                    if (q[1]<profile.temple || q[1]>chin) continue;
                    const double distance = std::min(std::abs(q[0]-curve(profile.y,profile.left,q[1])),
                        std::abs(q[0]-curve(profile.y,profile.right,q[1])));
                    if (distance > .035*faceWidth) continue;
                    ++matching;
                    first = std::min(first,q[1]);
                    last = std::max(last,q[1]);
                }
                if (matching > .55*points.size() && last-first > .4*(chin-profile.temple))
                    skinOutlines.push_back(targets[id]);
            }
        }
        if (role!="hair_front" && role!="hair_side") continue;
        const auto target=readControlMap(targets,id,710);
        if (target.sourceObjectRef().if_contains("hair_shell_offset") ||
            target.sourceObjectRef().if_contains("hair_side_shell")) continue;
        const auto contour = contracts::ngRigPoints(read(observation::ngRigAlphaContour(material,context),"points"));
        HairTarget hair{target,contracts::ngRigPoints(read(target,"world"))};
        for (std::size_t i=0; i<hair.adjacent.size(); ++i) {
            const auto& edge = i == 0 ? profile.left : profile.right;
            const auto adjacent = [&](Point2 p) {
                const auto q = profile.frame.local(p);
                if (q[1]>=chin) return false;
                const double gap = (i == 0 ? -1. : 1.)*(q[0]-curve(profile.y,edge,q[1]));
                return gap >= 0. || std::abs(gap) < hairBand;
            };
            hair.adjacent[i] = std::ranges::any_of(contour,adjacent);
        }
        if (nose && role=="hair_front") {
            const double width=.09*faceWidth;
            double tip=profile.temple;
            for (const auto p : contour) {
                const auto q=profile.frame.local(p);
                if (std::abs(q[0]-(*nose)[0])<width) tip=std::max(tip,q[1]);
            }
            const double gap=(*nose)[1]-noseHalfHeight-tip;
            if (gap>0. && gap<.16*faceWidth) {
                hair.noseClearance=gap;
                for (const auto p : contour) {
                    const auto q=profile.frame.local(p);
                    if (std::abs(q[0]-(*nose)[0])<2.*width && q[1]>tip-.14*faceWidth)
                        hair.noseEdge.append(p);
                }
            }
        }
        if (hair.adjacent[0] || hair.adjacent[1] || !hair.noseEdge.empty())
            hairTargets.push_back(std::move(hair));
    }
    auto matrix = contracts::ngRigNumbers(read(skinTarget, "parent_to_root"));
    const double m00 = matrix[0];
    const double m11 = matrix[4];
    const double m01 = matrix[1];
    const double m10 = matrix[3];
    const double determinant = m00 * m11 - m01 * m10;
    auto xs = contracts::ngRigNumbers(read(skinTarget, "xs")), ys = contracts::ngRigNumbers(read(skinTarget, "ys"));
    const bool skinDynamic = contracts::ngRigGet(skinTarget,
        compat::RetainedString::fromStaticLiteral("grid_dynamic"),Json(false)).as_bool();
    const auto projectSkin = [&](Point2 world, Slice<Point2> offsets) {
        return controls_detail::projected(profile.frame.local(world),profile,matrix,determinant,offsets,xs,ys);
    };
    const auto projectFollower = [&](const SkinFollower& follower, Point2 world, Slice<Point2> offsets) {
        const auto& grid=follower.grid;
        return controls_detail::projected(profile.frame.local(world),profile,grid.frame,grid.determinant,offsets,
            grid.xs,grid.ys);
    };
    const auto fieldAt = [](const ContourSample& sample, Slice<Point2> field) {
        Point2 delta{0.,0.};
        if (sample.mapped) for (std::size_t j=0; j<3; ++j)
            for (std::size_t axis=0; axis<2; ++axis)
                delta[axis]+=sample.weights[j]*field[sample.vertices[j]][axis];
        return delta;
    };
    const auto skinMotion = [&](Point2 world, Point2 delta, Slice<Point2> offsets) {
        if (!skinDynamic) return delta;
        const auto before=projectSkin(world,offsets);
        const auto after=projectSkin({world[0]+delta[0],world[1]+delta[1]},offsets);
        return Point2{after[0]-before[0],after[1]-before[1]};
    };
    const auto followerValues = [&](const SkinFollower& follower, FaceKeyIndex key,
            Slice<Point2> offsets, Slice<Point2> field) {
        Slice<double> values;
        const auto other=follower.grid.offsets.find(key);
        enforce(other!=follower.grid.offsets.end(),"Face surface is missing its native angle key",719);
        for (const auto& sample : follower.samples) {
            auto delta=fieldAt(sample,field);
            const auto world=sample.section;
            if (!follower.sameGrid || follower.grid.dynamic!=skinDynamic) {
                const auto motion=skinMotion(world,delta,offsets);
                delta=motion;
                if (follower.grid.dynamic && (motion[0]!=0. || motion[1]!=0.)) {
                    const auto before=projectFollower(follower,world,other->second);
                    for (unsigned pass=0; pass<12; ++pass) {
                        const Point2 moved{world[0]+delta[0],world[1]+delta[1]};
                        const auto result=projectFollower(follower,moved,other->second);
                        const Point2 error{before[0]+motion[0]-result[0],before[1]+motion[1]-result[1]};
                        if (std::hypot(error[0],error[1])<1e-5) break;
                        constexpr double h=.01;
                        const auto dx=projectFollower(follower,{moved[0]+h,moved[1]},other->second);
                        const auto dy=projectFollower(follower,{moved[0],moved[1]+h},other->second);
                        const double a=(dx[0]-result[0])/h,b=(dy[0]-result[0])/h;
                        const double c=(dx[1]-result[1])/h,d=(dy[1]-result[1])/h;
                        const double det=a*d-b*c;
                        enforce(std::isfinite(det) && std::abs(det)>1e-8,
                            "Face surface projection is singular",733);
                        delta[0]+=(d*error[0]-b*error[1])/det;
                        delta[1]+=(a*error[1]-c*error[0])/det;
                    }
                }
            }
            const auto& frame=follower.rootToLocal;
            values.append(frame[0]*delta[0]+frame[1]*delta[1]);
            values.append(frame[2]*delta[0]+frame[3]*delta[1]);
        }
        return values;
    };
    struct YawRidge {
        int side;
        Point2 temple, chin, seam, upper, lower;
    };
    std::map<std::size_t,YawRidge> yawRidges;
    const auto fittedLandmarks=program.sourceObjectRef().if_contains("head_anatomical_landmarks");
    struct JawKey {
        std::array<std::size_t,2> index;
        Point2 value;
        Slice<Point2> offsets, base;
        double jawRow;
    };
    std::vector<JawKey> jawKeys;
    Json jawFit;
    std::vector<Json> skinKeys;
    for (const auto& key : keys)
        if (read(key,"grid") == read(skinTarget,"grid")) skinKeys.push_back(key);
    const auto neutralPitch = [](const Json& key) {
        return std::abs(contracts::ngRigPoint(read(key,"value"))[1]) <= 1e-6;
    };
    std::stable_partition(skinKeys.begin(),skinKeys.end(),neutralPitch);
    for (const auto& key : skinKeys) {
        contracts::ngRigCheckpoint(context);
        const auto projection = contracts::ngRigNumbers(read(key, "projection"));
        enforce(projection.size() == 8, "Missing native XYZ projection", 728);
        const Point3 depthAxis{projection[2] * projection[5] - projection[4] * projection[3],
            projection[4] * projection[1] - projection[0] * projection[5], projection[0] * projection[3] - projection[2] * projection[1]};
        const double norm = std::sqrt(square(depthAxis[0]) + square(depthAxis[1]) + square(depthAxis[2]));
        enforce(norm > 1e-12, "Degenerate viewing-depth axis", 731);
        const double slope = (depthAxis[0] * profile.frame.tangent[0] + depthAxis[1] * profile.frame.tangent[1]) / norm;
        const auto value = contracts::ngRigPoint(read(key, "value"));
        const double jawRidgeBlend = std::lerp(baseJawRidgeBlend, upwardJawRidgeBlend, std::clamp(value[1], 0., 1.));
        const auto axisKey = contracts::ngRigNumbers(read(key, "key"));
        const std::array poseKey{sourceControlIndex(axisKey[0]), sourceControlIndex(axisKey[1])};
        const auto yaw = poseKey[0];
        const auto base = yawRidges.find(yaw);
        const bool pitch = !neutralPitch(key);
        const int side = base != yawRidges.end() ? base->second.side :
            std::abs(value[0]) <= 1e-6 || std::abs(slope) <= 1e-6 ? 0 : slope > 0 ? 1 : -1;
        const auto values = contracts::ngRigNumbers(read(key, "offsets"));
        Slice<Point2> offsets;
        for (std::size_t i = 0; i < values.size(); i += 2) offsets.append(Point2{values[i], values[i + 1]});
        const auto projected = [&](Point2 section) {
            return controls_detail::projected(section, profile, matrix, determinant, offsets, xs, ys);
        };
        const bool dynamic = contracts::ngRigGet(skinTarget,
            compat::RetainedString::fromStaticLiteral("grid_dynamic"), Json(false)).as_bool();
        const auto invertGrid = [&](Point2 world, Point2 wanted) {
            const auto original = projected(profile.frame.local(world));
            // A static Grid applies a translation sampled at the rest point.
            // Its inverse subtracts that translation from the desired position.
            if (!dynamic) return Point2{wanted[0]-original[0],wanted[1]-original[1]};
            auto candidate = world;
            for (unsigned iteration=0;iteration<20;++iteration) {
                const auto value=projected(profile.frame.local(candidate));
                const Point2 error{wanted[0]-value[0],wanted[1]-value[1]};
                if (std::hypot(error[0],error[1])<1e-5)
                    return Point2{candidate[0]-world[0],candidate[1]-world[1]};
                constexpr double h=.01;
                const auto dx=projected(profile.frame.local({candidate[0]+h,candidate[1]}));
                const auto dy=projected(profile.frame.local({candidate[0],candidate[1]+h}));
                const double a=(dx[0]-value[0])/h,b=(dy[0]-value[0])/h;
                const double c=(dx[1]-value[1])/h,d=(dy[1]-value[1])/h,det=a*d-b*c;
                enforce(std::isfinite(det)&&std::abs(det)>1e-8,"Cheek parent projection is singular",750);
                const Point2 step{(d*error[0]-b*error[1])/det,(a*error[1]-c*error[0])/det};
                double scale=1.;
                for (;scale>1./1024;scale*=.5) {
                    const auto next=projected(profile.frame.local({candidate[0]+step[0]*scale,candidate[1]+step[1]*scale}));
                    if (std::hypot(wanted[0]-next[0],wanted[1]-next[1])<std::hypot(error[0],error[1])) break;
                }
                candidate[0]+=step[0]*scale;candidate[1]+=step[1]*scale;
            }
            enforce(false,"Cheek residual inverse projection did not converge",750);
            return Point2{0.,0.};
        };
        const auto unprojectResidual = [&](Point2 world, Point2 residual) {
            if (residual[0] == 0. && residual[1] == 0.) return residual;
            const auto original = projected(profile.frame.local(world));
            return invertGrid(world,{original[0]+residual[0],original[1]+residual[1]});
        };
        Slice<bool> allowedSkin;
        allowedSkin.resize(skinWorld.size(),false);
        const double span = chin-profile.temple;
        const auto& edge = side < 0 ? profile.left : profile.right;
        const Point2 restTemple{curve(profile.y,edge,profile.temple),profile.temple};
        // Only the endpoints come from the inherited pose. The intervening
        // contour is built from the artwork, in its own temple-to-chin frame.
        const auto composedPoint = [&](Point2 section) {
            for (const auto triangle : skinTriangles.as_array()) {
                const auto ids = contracts::ngRigNumbers(triangle);
                const std::array v{sourceControlIndex(ids[0]),sourceControlIndex(ids[1]),sourceControlIndex(ids[2])};
                const auto w = controls_detail::barycentric(section,profile.frame.local(skinWorld[v[0]]),
                    profile.frame.local(skinWorld[v[1]]),profile.frame.local(skinWorld[v[2]]));
                if (!(w[0]>=-1e-7 && w[1]>=-1e-7 && w[2]>=-1e-7)) continue;
                Point2 result{0.,0.};
                for (std::size_t i=0; i<3; ++i) {
                    const auto p = projected(profile.frame.local(skinWorld[v[i]]));
                    result[0] += w[i]*p[0]; result[1] += w[i]*p[1];
                }
                return result;
            }
            return projected(section);
        };
        const auto posedTemple = composedPoint(restTemple);
        const Point2 restChin{curve(profile.y,edge,chin),chin};
        const auto posedChin = composedPoint(fittedMesh.empty() ? restChin : chinTip);
        const double poseDX = posedChin[0]-posedTemple[0], poseDY = posedChin[1]-posedTemple[1];
        const double poseLength = std::max(1e-8,std::hypot(poseDX,poseDY));
        const Point2 normal{poseDY/poseLength,-poseDX/poseLength};
        // Carry the neutral artwork's signed curvature into the two fixed
        // endpoints. Use its natural width and avoid adding a made-up bulge.
        const double restDX = restChin[0]-restTemple[0];
        const double restLength = std::hypot(restDX,span);
        const auto artworkTarget = [&](double y) {
            const double h = std::clamp((y-profile.temple)/span,0.,1.);
            const double x = curve(profile.y,edge,y);
            const double bulge = x-std::lerp(restTemple[0],restChin[0],h);
            const double relief = bulge*span/restLength*poseLength/restLength;
            return Point2{std::lerp(posedTemple[0],posedChin[0],h)+relief*normal[0],
                          std::lerp(posedTemple[1],posedChin[1],h)+relief*normal[1]};
        };
        // Blend through the adjoining painted spans so that the fixed
        // endpoints do not acquire a new tangent discontinuity.
        const auto provisionalContour = [&](Point2 section, Point2 current) {
            const double h = (section[1]-profile.temple)/span;
            const double join = smootherStep(h/.32)*smootherStep((1.-h)/.27);
            const auto wanted = artworkTarget(section[1]);
            return Point2{std::lerp(current[0],wanted[0],join),
                          std::lerp(current[1],wanted[1],join)};
        };
        const auto sideIndex = side < 0 ? 0 : 1;
        const auto& neckEdge = neckEdges[sideIndex];
        const auto edgeAt = [&](double y) { return curve(profile.y,edge,y); };
        const auto jawRow = jawRows[sideIndex];
        const auto& modelJaw = side<0 ? head_template::leftJaw : head_template::rightJaw;
        const auto& modelEar = side<0 ? head_template::leftEar : head_template::rightEar;
        const double templateJawRow=std::lerp(profile.temple,chin,(modelJaw[1]-.38)/(1.-.38));
        const double seamRow = jawRow.value_or(templateJawRow);
        const Point2 sourceM{edgeAt(seamRow),seamRow};
        const Point2 posedM = composedPoint(sourceM);
        std::optional<Point2> earContact;
        std::optional<Point2> neckContact;
        Json earEvidence;
        bool horizontalEar = false;
        bool horizontalNeck = false;
        double earDistance = INFINITY;
        double neckDistance = INFINITY;
        // Choose the nearest first hit along the horizontal line through M.
        // If the two painted silhouettes miss this row, allow a translation
        // to the closest available contact, with height change penalized.
        const auto consider = [&](Point2 p, bool horizontal, std::optional<Point2>& contact,
                                  bool& hasHorizontal, double& distance) {
            const double score = std::hypot(p[0]-posedM[0],4.*(p[1]-posedM[1]));
            if ((!horizontal && hasHorizontal) || (horizontal == hasHorizontal && score >= distance))
                return false;
            contact = p;
            hasHorizontal = horizontal;
            distance = score;
            return true;
        };
        if (!pitch && side && jawRow) {
            std::optional<Point2> previous;
            for (const auto& [row,x] : neckEdge) {
                const Point2 p{x,row*step};
                consider(p,p[1]==posedM[1],neckContact,horizontalNeck,neckDistance);
                if (previous && p[1]-(*previous)[1] <= 4.*step &&
                    (*previous)[1] <= posedM[1] && posedM[1] < p[1]) {
                    const auto t = (posedM[1]-(*previous)[1])/(p[1]-(*previous)[1]);
                    consider({std::lerp((*previous)[0],p[0],t),posedM[1]},true,
                        neckContact,horizontalNeck,neckDistance);
                }
                previous = p;
            }
        }
        const auto& ear = earsBySide[side < 0 ? 0 : 1];
        if (side && ear.id) {
            for (const auto earKey : keys) {
                if (read(earKey,"grid") != read(ear.target,"grid") || read(earKey,"key") != read(key,"key")) continue;
                const auto axesX = contracts::ngRigNumbers(read(ear.target,"xs"));
                const auto axesY = contracts::ngRigNumbers(read(ear.target,"ys"));
                const auto frame = contracts::ngRigNumbers(read(ear.target,"parent_to_root"));
                const double det = frame[0]*frame[4]-frame[1]*frame[3];
                const auto baked = contracts::ngRigNumbers(read(earKey,"offsets"));
                Slice<Point2> earOffsets;
                for (std::size_t i=0;i<baked.size();i+=2) earOffsets.append(Point2{baked[i],baked[i+1]});
                const auto earWorld = contracts::ngRigPoints(read(ear.target,"world"));
                Slice<Point2> posedEar;
                for (const auto p : earWorld) {
                    const auto offset = controls_detail::gridSample(earOffsets,axesX,axesY,
                        controls_detail::gridLocal(p,frame,det));
                    posedEar.append(Point2{p[0]+frame[0]*offset[0]+frame[1]*offset[1],
                                           p[1]+frame[3]*offset[0]+frame[4]*offset[1]});
                }
                const auto triangles = read(read(ear.target,"mapping"),"triangles").as_array();
                const auto poseAttachment = [&](Point2 p) -> std::optional<Point2> {
                    for (const auto& triangle : triangles) {
                        const auto indices = contracts::ngRigNumbers(triangle);
                        const std::array vertex{sourceControlIndex(indices[0]),sourceControlIndex(indices[1]),
                                                sourceControlIndex(indices[2])};
                        const auto w = controls_detail::barycentric(p,earWorld[vertex[0]],
                            earWorld[vertex[1]],earWorld[vertex[2]]);
                        if (!(w[0]>=-1e-7 && w[1]>=-1e-7 && w[2]>=-1e-7)) continue;
                        Point2 attachment{0.,0.};
                        for (std::size_t j=0;j<3;++j)
                            for (std::size_t axis=0;axis<2;++axis)
                                attachment[axis] += w[j]*posedEar[vertex[j]][axis];
                        return attachment;
                    }
                    return {};
                };
                if (const auto attachment = poseAttachment(ear.attachment)) {
                    consider(*attachment, std::abs((*attachment)[1]-posedM[1]) < 1e-7,
                        earContact, horizontalEar, earDistance);
                    earEvidence = record({{"source",point(ear.attachment)}});
                }
                break;
            }
        }
        enforce(pitch || !side || !jawRow || earContact || neckContact,
            "Detected jaw angle has no ear or neck contact",751);
        std::optional<Point2> seam;
        Json neckJunction;
        if (!pitch && side) {
            const bool useEar = earContact && (!neckContact ||
                (horizontalEar != horizontalNeck ? horizontalEar : earDistance <= neckDistance));
            seam = useEar ? earContact : neckContact;
            if (!seam) seam = provisionalContour(sourceM,posedM);
            neckJunction = record({{"section_y",Json(seamRow)},{"target",point(*seam)},
                {"source_m",point(toRoot(sourceM))},{"posed_m",point(posedM)},
                {"source_kind",Json(jawRow ? "jaw_angle" : "midpoint")},
                {"contact_kind",Json(useEar ? "ear" : neckContact ? "neck" : "midpoint")},
                {"horizontal_contact",Json(useEar ? horizontalEar : horizontalNeck)}});
            if (earContact) {
                neckJunction.sourceIndexAssignSlot("ear_attachment") = point(*earContact);
                neckJunction.sourceIndexAssignSlot("ear") = Json(ear.id);
                neckJunction.sourceIndexAssignSlot("ear_contact_source") = read(earEvidence,"source");
            }
            if (neckContact) neckJunction.sourceIndexAssignSlot("neck_edge") = point(*neckContact);
        }
        // The two quadratic arcs share a tangent at the ear/neck junction.
        // Its direction lies between the two chords, so both arcs turn in the
        // same direction. Limit handles to keep progress along each chord.
        Point2 upperHandle{}, lowerHandle{};
        if (pitch && base != yawRidges.end()) {
            const auto& reference = base->second;
            const double x = reference.chin[0]-reference.temple[0];
            const double y = reference.chin[1]-reference.temple[1];
            const double lengthSquared = x*x+y*y;
            // The endpoint chord determines the rotation and the uniform scale.
            const double a = (poseDX*x+poseDY*y)/lengthSquared;
            const double b = (poseDY*x-poseDX*y)/lengthSquared;
            const auto rotate = [&](Point2 point) {
                const double dx = point[0]-reference.temple[0];
                const double dy = point[1]-reference.temple[1];
                return Point2{posedTemple[0]+a*dx-b*dy,posedTemple[1]+b*dx+a*dy};
            };
            seam = rotate(reference.seam);
            upperHandle = rotate(reference.upper);
            lowerHandle = rotate(reference.lower);
            neckJunction = record({{"section_y",Json(seamRow)},{"target",point(*seam)},
                {"source_m",point(toRoot(sourceM))},{"posed_m",point(posedM)},
                {"source_kind",Json(jawRow ? "jaw_angle" : "midpoint")},
                {"contact_kind",Json("yaw_ridge")}});
        } else if (seam) {
            const Point2 upper{(*seam)[0]-posedTemple[0],(*seam)[1]-posedTemple[1]};
            const Point2 lower{posedChin[0]-(*seam)[0],posedChin[1]-(*seam)[1]};
            const double upperLength = std::hypot(upper[0],upper[1]);
            const double lowerLength = std::hypot(lower[0],lower[1]);
            const Point2 bisector{upper[0]/std::max(upperLength,1e-8)+lower[0]/std::max(lowerLength,1e-8),
                                  upper[1]/std::max(upperLength,1e-8)+lower[1]/std::max(lowerLength,1e-8)};
            const double norm = std::hypot(bisector[0],bisector[1]);
            if (upperLength < 1e-8 || lowerLength < 1e-8 || norm < 1e-6) {
                seam.reset();
            } else {
                const double upperSpan = seamRow-profile.temple;
                const double lowerSpan = chin-seamRow;
                const double speed = .48*std::min(upperLength/upperSpan,lowerLength/lowerSpan)/norm;
                for (std::size_t axis=0;axis<2;++axis) {
                    upperHandle[axis] = (*seam)[axis]-speed*upperSpan*bisector[axis];
                    lowerHandle[axis] = (*seam)[axis]+speed*lowerSpan*bisector[axis];
                }
                yawRidges.emplace(yaw,YawRidge{side,posedTemple,posedChin,*seam,upperHandle,lowerHandle});
            }
        }
        const auto quadratic = [](Point2 start, Point2 handle, Point2 end, double t) {
            const double u = 1.-t;
            return Point2{u*u*start[0]+2.*u*t*handle[0]+t*t*end[0],
                          u*u*start[1]+2.*u*t*handle[1]+t*t*end[1]};
        };
        // Project the anatomical joints on the fitted template, then join
        // the four points in order without introducing intermediate extrema.
        const std::span<const double> poseProjection{projection.begin(),projection.size()};
        std::vector<Point2> rawHead;
        if (side) for (const auto p : fittedMesh) rawHead.push_back(head_surface::project(p,poseProjection));
        const head_surface::ProjectedSkin redFace(rawHead,side);
        const auto registeredRidge=side && !fittedMesh.empty() ? head_surface::projectedRidge(
            fittedMesh,fittedJoints[sideIndex],
            lowerSections[sideIndex],rawHead,poseProjection,side,posedTemple,posedChin,2.*step,earContact) :
            std::optional<head_surface::Ridge>{};
        const bool useHeadTemplate=side && (fittedLandmarks || registeredRidge);
        const double legacyEarRow=std::lerp(profile.temple,seamRow,
            std::clamp((modelEar[1]-.38)/(modelJaw[1]-.38),.22,.81));
        const auto fittedEar=fittedJoints[sideIndex][1];
        const auto earSource = earContact ? contracts::ngRigPoint(read(earEvidence,"source")) :
            Point2{fittedEar[0],fittedEar[1]};
        const double templateEarRow=registeredRidge || earContact ? std::clamp(
            profile.frame.local(earSource)[1],profile.temple+.10*span,
            std::max(profile.temple+.10*span,seamRow-step)) : legacyEarRow;
        const std::array<double,4> sourceRows{profile.temple,templateEarRow,seamRow,chin};
        std::array<Point2,4> anchors{};
        std::array<double,4> tangent{}, axialTangent{};
        if (registeredRidge) {
            anchors=registeredRidge->anchors;
            neckJunction=record({{"contact_kind",Json("standard_surface_fit")},
                {"upper",point(anchors[0])},{"ear_attachment",point(anchors[1])},
                {"jaw_angle",point(anchors[2])},{"original_jaw",point(registeredRidge->originalJaw)},
                {"chin",point(anchors[3])}});
            if (earContact) neckJunction.sourceIndexAssignSlot("ear_contact_source") = point(earSource);
            Array guide;
            for (std::size_t segment=0; segment<3; ++segment) {
                Array samples;
                for (int i=0; i<=32; ++i) samples.append(point(registeredRidge->at(segment,i/32.)));
                guide.append(Json(samples));
            }
            neckJunction.sourceIndexAssignSlot("guide") = Json(guide);
            if (registeredRidge->depthEnd)
                neckJunction.sourceIndexAssignSlot("lower_depth_end")=point(*registeredRidge->depthEnd);
        } else if (useHeadTemplate) {
            const auto project3D = [&](Point3 p) {
                return Point2{projection[0]*p[0]+projection[2]*p[1]+projection[4]*p[2]+projection[6],
                    projection[1]*p[0]+projection[3]*p[1]+projection[5]*p[2]+projection[7]};
            };
            const auto fittedPoint = [&](const char* key) {
                const auto p=contracts::ngRigNumbers(read(*fittedLandmarks,key));
                return project3D({p[0],p[1],p[2]});
            };
            anchors={posedTemple,fittedPoint(side<0 ? "left_ear" : "right_ear"),
                fittedPoint(side<0 ? "left_jaw" : "right_jaw"),posedChin};
            if (earContact) anchors[1] = *earContact;
            // Artwork contacts can be above or below their source rows.
            // Parameterize those contacts along the posed temple-chin axis.
            const Point2 axial{poseDX/poseLength,poseDY/poseLength};
            std::array<double,4> along{}, across{};
            for (std::size_t i=0;i<anchors.size();++i) {
                const double x=anchors[i][0]-posedTemple[0], y=anchors[i][1]-posedTemple[1];
                along[i]=x*axial[0]+y*axial[1];
                across[i]=x*normal[0]+y*normal[1];
            }
            const auto slopes = [&](const auto& values, auto& derivatives) {
                const auto secant = [&](std::size_t i) {
                    return (values[i+1]-values[i])/(sourceRows[i+1]-sourceRows[i]);
                };
                derivatives[0]=secant(0);
                derivatives[3]=secant(2);
                for (std::size_t i=1;i<3;++i) {
                    const double a=secant(i-1), b=secant(i);
                    derivatives[i]=a*b>0. ? 2.*a*b/(a+b) : 0.;
                }
            };
            slopes(across,tangent);
            slopes(along,axialTangent);

            // The skin ends at the painted temple. Use the fitted crown as
            // the virtual continuation above it to set the upper tangent.
            const auto crown=fittedPoint("crown");
            const Point2 towardTemple{posedTemple[0]-crown[0],posedTemple[1]-crown[1]};
            const double crownAdvance=towardTemple[0]*axial[0]+towardTemple[1]*axial[1];
            if (crownAdvance>step) {
                const double sectionWidth=sourceRows[1]-sourceRows[0];
                const double secant=across[1]/sectionWidth;
                const double transverse=towardTemple[0]*normal[0]+towardTemple[1]*normal[1];
                const double slope=transverse/crownAdvance*axialTangent[0];
                tangent[0]=std::clamp(slope,std::min(0.,2.*secant),std::max(0.,2.*secant));
            }
            neckJunction=record({{"contact_kind",Json(fittedMesh.empty() ? "anatomical_ridge" :
                "standard_surface_fallback")},{"crown",point(crown)},
                {"temple",point(anchors[0])},{"ear_attachment",point(anchors[1])},
                {"jaw_angle",point(anchors[2])},{"chin",point(anchors[3])}});
            if (earContact) neckJunction.sourceIndexAssignSlot("ear_contact_source") = point(ear.attachment);
        }
        const auto fittedContour = [&](double y) {
            std::size_t segment=0;
            while (segment<2 && y>sourceRows[segment+1]) ++segment;
            const double width=sourceRows[segment+1]-sourceRows[segment];
            const double t=std::clamp((y-sourceRows[segment])/width,0.,1.), u=1.-t;
            if (registeredRidge) return registeredRidge->at(segment,t);
            const Point2 axial{poseDX/poseLength,poseDY/poseLength};
            const auto component = [&](std::size_t i, Point2 axis) {
                return (anchors[i][0]-posedTemple[0])*axis[0]+(anchors[i][1]-posedTemple[1])*axis[1];
            };
            const double along=std::lerp(component(segment,axial),component(segment+1,axial),t*t*(3.-2.*t))+
                width*t*u*(u*axialTangent[segment]-t*axialTangent[segment+1]);
            const double across=std::lerp(component(segment,normal),component(segment+1,normal),t*t*(3.-2.*t))+
                width*t*u*(u*tangent[segment]-t*tangent[segment+1]);
            return Point2{posedTemple[0]+along*axial[0]+across*normal[0],
                posedTemple[1]+along*axial[1]+across*normal[1]};
        };
        const auto targetContour = [&](Point2 section, Point2 current) {
            if (useHeadTemplate) return fittedContour(section[1]);
            if (!seam) return provisionalContour(section,current);
            if (section[1] <= seamRow)
                return quadratic(posedTemple,upperHandle,*seam,
                    std::clamp((section[1]-profile.temple)/(seamRow-profile.temple),0.,1.));
            return quadratic(*seam,lowerHandle,posedChin,
                std::clamp((section[1]-seamRow)/(chin-seamRow),0.,1.));
        };
        const auto anchoredEar = earContact && useHeadTemplate ? earContact :
            registeredRidge ? std::optional{registeredRidge->anchors[1]} : std::nullopt;
        if (seam && !useHeadTemplate) {
            neckJunction.sourceIndexAssignSlot("temple") = point(posedTemple);
            neckJunction.sourceIndexAssignSlot("upper_handle") = point(upperHandle);
            neckJunction.sourceIndexAssignSlot("lower_handle") = point(lowerHandle);
            neckJunction.sourceIndexAssignSlot("chin") = point(posedChin);
        }
        auto outline = contourSamples[side < 0 ? 0 : 1];
        auto edgeRows = profile.y.duplicate();
        const auto insertContourRow = [&](double rowY) {
            const Point2 section{edgeAt(rowY),rowY};
            ContourSample sample{section};
            for (const auto& triangle : skinTriangles.as_array()) {
                const auto indices = contracts::ngRigNumbers(triangle);
                for (std::size_t j=0;j<3;++j) sample.vertices[j] = sourceControlIndex(indices[j]);
                sample.weights = controls_detail::barycentric(section,
                    profile.frame.local(skinWorld[sample.vertices[0]]),
                    profile.frame.local(skinWorld[sample.vertices[1]]),
                    profile.frame.local(skinWorld[sample.vertices[2]]));
                if (sample.weights[0]>=-1e-7 && sample.weights[1]>=-1e-7 && sample.weights[2]>=-1e-7) {
                    sample.mapped = true;
                    break;
                }
            }
            const auto row = std::ranges::lower_bound(outline,rowY,{},[](const auto& sample) {
                return sample.section[1];
            });
            if (row != outline.end() && row->section[1] == rowY) *row = sample;
            else outline.insert(row,sample);
        };
        if (seam || useHeadTemplate) insertContourRow(seamRow);
        if (useHeadTemplate) insertContourRow(templateEarRow);
        if (seam || useHeadTemplate) {
            edgeRows = {};
            for (const auto& sample : outline) edgeRows.append(sample.section[1]);
        }
        Slice<Point2> edgeResidual;
        Array ridgeSamples;
        const auto inheritedPoint = [&](const ContourSample& sample) {
            if (!sample.mapped) return projected(sample.section);
            Point2 current{0.,0.};
            for (std::size_t i=0; i<3; ++i) {
                const auto q = projected(profile.frame.local(skinWorld[sample.vertices[i]]));
                for (std::size_t axis=0; axis<2; ++axis) current[axis] += sample.weights[i]*q[axis];
            }
            return current;
        };
        if (side) {
            const double strength = useHeadTemplate ? smootherStep(std::abs(value[0])/.5) :
                seam ? 1. : smootherStep(std::abs(slope)/.34);
            // Match the lower ridge blend at E without a step in the upper ridge.
            const double earTransition = .2*(templateEarRow-profile.temple);
            std::vector<Point2> inherited;
            inherited.reserve(outline.size());
            for (const auto& sample : outline) inherited.push_back(inheritedPoint(sample));
            const bool fixedEar = anchoredEar.has_value();
            Point2 earShift{0.,0.};
            if (fixedEar) {
                const auto at = std::ranges::find(outline,templateEarRow,
                    [](const auto& sample) { return sample.section[1]; });
                const auto current = inherited[static_cast<std::size_t>(at-outline.begin())];
                earShift = {(*anchoredEar)[0]-current[0],(*anchoredEar)[1]-current[1]};
            }
            for (std::size_t i=0; i<outline.size(); ++i) {
                const auto& sample = outline[i];
                const double y = sample.section[1];
                if (y <= profile.temple || y >= chin) {
                    edgeResidual.append(Point2{0.,0.});
                    continue;
                }
                const auto current = inherited[i];
                auto wanted = targetContour(sample.section,
                    useHeadTemplate ? projected(sample.section) : current);
                if (fixedEar && y==templateEarRow) wanted = *anchoredEar;
                if (fixedEar && y>templateEarRow) {
                    // Both ends of the blend share E. Ease the attachment
                    // displacement out along the original outline toward J.
                    const double weight = smootherStep((chin-y)/(chin-templateEarRow));
                    for (std::size_t axis=0; axis<2; ++axis)
                        wanted[axis] = std::lerp(current[axis]+weight*earShift[axis],
                            wanted[axis],jawRidgeBlend);
                }
                Point2 residual{strength*(wanted[0]-current[0]),strength*(wanted[1]-current[1])};
                if (!useHeadTemplate) {
                    // Samples run from the temple toward the chin. Rotating
                    // the posed tangent toward the visible side gives the
                    // outward normal, including on the inclined jaw.
                    const auto a = inherited[i>2 ? i-2 : 0];
                    const auto b = inherited[std::min(i+2,inherited.size()-1)];
                    const double dx = b[0]-a[0], dy = b[1]-a[1];
                    const double length = std::hypot(dx,dy);
                    const double outward = length > 1e-8 ?
                        side*(dy*residual[0]-dx*residual[1])/length : 0.;
                    // Ease into the correction to avoid a jump in its
                    // tangential component where the normal component is zero.
                    const double weight = smootherStep(outward/step);
                    for (auto& delta : residual) delta *= weight;
                }
                if (!redFace.edges.empty()) {
                    const double safe=redFace.clearance({current[0]+residual[0],current[1]+residual[1]});
                    const double weight=smootherStep(safe/(3.*step));
                    for (auto& delta : residual) delta *= weight;
                    if (redFace.clearance({current[0]+residual[0],current[1]+residual[1]})<.01)
                        residual={0.,0.};
                }
                // Samples on the inherited outline and the fitted ridge share
                // the source rows of J, M and E even after projection.
                const double blend = fixedEar ? 1. : std::lerp(jawRidgeBlend, 1.,
                    smootherStep((templateEarRow-y)/earTransition));
                for (auto& delta : residual) delta *= blend;
                const auto displaced = [&] { return Point2{current[0]+residual[0],current[1]+residual[1]}; };
                if (blend != 1. && !redFace.edges.empty() &&
                    redFace.clearance(displaced()) < .01)
                    residual = {0.,0.};
                if (fixedEar && y==templateEarRow && redFace.clearance(*anchoredEar) >= .01)
                    residual = earShift;
                edgeResidual.append(residual);
            }
            if (useHeadTemplate) {
                // The projected 3D section and the painted outline have
                // different sample spacing. Fair their join in pose space
                // before imposing any constraints on the Part mesh.
                const double band=.05*span;
                std::vector<Point2> guide;
                for (std::size_t i=0;i<outline.size();++i)
                    guide.push_back({inherited[i][0]+edgeResidual[i][0],inherited[i][1]+edgeResidual[i][1]});
                const auto smooth = [&](double y) {
                    Point2 sum{0.,0.};
                    double total=0.;
                    const auto first=std::ranges::lower_bound(outline,y-band,{},[](const auto& sample) {
                        return sample.section[1];
                    });
                    for (auto it=first; it!=outline.end() && it->section[1]<y+band; ++it) {
                        const auto index=static_cast<std::size_t>(it-outline.begin());
                        const double weight=smootherStep(1.-std::abs(it->section[1]-y)/band);
                        for (std::size_t axis=0;axis<2;++axis) sum[axis]+=weight*guide[index][axis];
                        total+=weight;
                    }
                    return Point2{sum[0]/total,sum[1]/total};
                };
                Point2 earAdjustment{0.,0.};
                if (fixedEar && redFace.clearance(*anchoredEar)>=.01) {
                    const auto fairEar=smooth(templateEarRow);
                    for (std::size_t axis=0;axis<2;++axis)
                        earAdjustment[axis]=(*anchoredEar)[axis]-fairEar[axis];
                }
                for (std::size_t i=0;i<outline.size();++i) {
                    const double y=outline[i].section[1];
                    if (y<=profile.temple || y>=chin) continue;
                    auto target=smooth(y);
                    const double pinWeight=smootherStep(1.-std::abs(y-templateEarRow)/(2.*band));
                    for (std::size_t axis=0;axis<2;++axis) target[axis]+=pinWeight*earAdjustment[axis];
                    const double taper=smootherStep(std::min(y-profile.temple,chin-y)/band);
                    for (std::size_t axis=0;axis<2;++axis)
                        target[axis]=std::lerp(inherited[i][axis],target[axis],taper);
                    if (!redFace.edges.empty()) {
                        const double clearance=std::min(0.,redFace.clearance(inherited[i]));
                        target[0]+=side*std::max(0.,clearance-redFace.clearance(target));
                    }
                    if (fixedEar && y==templateEarRow && redFace.clearance(*anchoredEar)>=.01)
                        target=*anchoredEar;
                    edgeResidual[i]={target[0]-inherited[i][0],target[1]-inherited[i][1]};
                }
            }
        }
        Slice<double> residualX, residualY;
        const auto cacheContourResidual = [&] {
            residualX = {};
            residualY = {};
            for (const auto delta : edgeResidual) {
                residualX.append(delta[0]);
                residualY.append(delta[1]);
            }
        };
        cacheContourResidual();
        const auto contourRepair = [&](Point2 world) {
            const auto p = profile.frame.local(world);
            if (!side || p[1] <= profile.temple || p[1] >= chin) return Point2{0.,0.};
            const double mid = profile.midline(p[1]);
            const double radius = side*(curve(profile.y,edge,p[1])-mid);
            if (radius <= 1e-8) return Point2{0.,0.};
            const double lateral = smootherStep((side*(p[0]-mid)/radius-.5)/.5);
            return Point2{lateral*curve(edgeRows,residualX,p[1]),lateral*curve(edgeRows,residualY,p[1])};
        };
        // Outline triangles can have a vertex outside the painted bounds.
        // Include those vertices in the fit; exact interpolated anchors still
        // protect the chin tip and feature positions.
        if (side) for (const auto& sample : outline) {
            if (!sample.mapped || sample.section[1] <= profile.temple || sample.section[1] >= chin) continue;
            for (const auto vertex : sample.vertices) {
                const auto section = profile.frame.local(skinWorld[vertex]);
                const double middle = profile.midline(section[1]);
                const bool lowerEdge=sample.section[1]>std::lerp(profile.mouth,chin,.55) &&
                    section[1]>std::lerp(profile.mouth,chin,.55);
                if (!pinned[vertex] && (lowerEdge || side*(section[0]-middle) >
                    .5*side*(curve(profile.y,edge,section[1])-middle)))
                    allowedSkin[vertex] = true;
            }
        }
        const auto initializeSkinField = [&] {
            Slice<Point2> field;
            for (std::size_t i = 0; i < skinWorld.size(); ++i) {
                const auto world = skinWorld[i];
                const auto repair = !pinned[i] ? contourRepair(world) : Point2{0.,0.};
                const auto result = unprojectResidual(world,repair);
                const auto skinInverse = contracts::ngRigNumbers(read(skinTarget, "root_to_local_direction"));
                const Point2 rounded{std::rint((skinInverse[0] * result[0] + skinInverse[1] * result[1]) * 1e5) / 1e5,
                    std::rint((skinInverse[2] * result[0] + skinInverse[3] * result[1]) * 1e5) / 1e5};
                const double skinDeterminant = skinInverse[0] * skinInverse[3] - skinInverse[1] * skinInverse[2];
                field.append(Point2{(skinInverse[3] * rounded[0] - skinInverse[1] * rounded[1]) / skinDeterminant,
                    (skinInverse[0] * rounded[1] - skinInverse[2] * rounded[0]) / skinDeterminant});
            }
            return field;
        };
        for (std::size_t i=0; i<skinWorld.size(); ++i) {
            if (pinned[i]) continue;
            const auto repair = contourRepair(skinWorld[i]);
            if (repair[0] != 0. || repair[1] != 0.) allowedSkin[i] = true;
        }
        // Preserve the interpolated feature point, not every corner of its
        // containing triangle. Coarse real meshes otherwise lose most of their
        // cheek boundary simply because a mouth anchor shares that triangle.
        Slice<Slice<double>> anchorBasis;
        for (const auto constraint : anchorConstraints) {
            Slice<double> row; row.resize(skinWorld.size(), 0.);
            for (std::size_t j = 0; j < 3; ++j) {
                const auto vertex = constraint.vertices[j];
                if (allowedSkin[vertex] && !pinned[vertex]) row[vertex] = constraint.weights[j];
            }
            // Reorthogonalization handles coincident and nearly coincident
            // feature anchors without an ill-conditioned iterative projection.
            for (unsigned pass = 0; pass < 2; ++pass) for (const auto basis : anchorBasis) {
                double dot = 0;
                for (std::size_t i = 0; i < row.size(); ++i) dot += row[i] * basis[i];
                for (std::size_t i = 0; i < row.size(); ++i) row[i] -= dot * basis[i];
            }
            double norm = 0;
            for (const double value : row) norm += value * value;
            norm = std::sqrt(norm);
            if (norm < 1e-10) continue;
            for (auto& value : row) value /= norm;
            anchorBasis.append(row);
        }
        const auto preserveAnchors = [&](Slice<Point2> field) {
            for (const auto& basis : anchorBasis) {
                Point2 error{0., 0.};
                for (std::size_t i = 0; i < field.size(); ++i)
                    for (std::size_t axis = 0; axis < 2; ++axis) error[axis] += basis[i] * field[i][axis];
                for (std::size_t i = 0; i < field.size(); ++i)
                    for (std::size_t axis = 0; axis < 2; ++axis) field[i][axis] -= basis[i] * error[axis];
            }
        };
        const ContourSample* junctionSample = nullptr;
        Slice<double> junctionDirection;
        Point2 junctionDelta{0.,0.};
        const bool fixedEar = anchoredEar.has_value();
        if (!dynamic && (fixedEar || (seam && !registeredRidge))) {
            const auto at = std::ranges::find_if(outline,[&](const auto& sample) {
                return sample.mapped && sample.section[1] == (fixedEar ? templateEarRow : seamRow);
            });
            if (at != outline.end()) {
                junctionSample = &*at;
                junctionDirection.resize(skinWorld.size(), 0.);
                for (std::size_t j=0;j<3;++j) {
                    const auto vertex = at->vertices[j];
                    if (allowedSkin[vertex] && !pinned[vertex])
                        junctionDirection[vertex] = at->weights[j];
                }
                for (const auto& basis : anchorBasis) {
                    double component = 0.;
                    for (std::size_t i=0;i<junctionDirection.size();++i)
                        component += junctionDirection[i]*basis[i];
                    for (std::size_t i=0;i<junctionDirection.size();++i)
                        junctionDirection[i] -= component*basis[i];
                }
                double norm = 0.;
                for (const auto value : junctionDirection) norm += value*value;
                if (norm > 1e-10) {
                    for (auto& value : junctionDirection) value /= norm;
                    junctionDelta = edgeResidual[static_cast<std::size_t>(at-outline.begin())];
                } else {
                    junctionDirection = {};
                }
            }
        }
        const auto constrainJunction = [&](Slice<Point2> field, Point2 wanted) {
            if (junctionDirection.empty()) return;
            for (std::size_t j=0;j<3;++j)
                for (std::size_t axis=0;axis<2;++axis)
                    wanted[axis] -= junctionSample->weights[j]*field[junctionSample->vertices[j]][axis];
            for (std::size_t i=0;i<field.size();++i)
                for (std::size_t axis=0;axis<2;++axis)
                    field[i][axis] += junctionDirection[i]*wanted[axis];
        };
        const auto fitSkin = [&] {
            auto skinField = initializeSkinField();
            preserveAnchors(skinField);
            constrainJunction(skinField,junctionDelta);
            // Fit the painted contour inside the triangles. A mesh vertex can
            // sit well outside the painted outline, so assigning the offset at
            // the vertex's own height alone misses the recess between vertices.
            if (side) {
                struct ContourConstraint {
                    const ContourSample* sample;
                    Point2 displacement;
                };
                std::vector<ContourConstraint> constraints;
                const auto appendConstraint = [&](const ContourSample& sample, Point2 residual) {
                    const auto gridPoint = projected(sample.section);
                    constraints.push_back({&sample,invertGrid(toRoot(sample.section),
                        {gridPoint[0]+residual[0],gridPoint[1]+residual[1]})});
                };
                for (std::size_t i=0; i<outline.size(); ++i) {
                    const auto& sample = outline[i];
                    if (!sample.mapped || sample.section[1] <= profile.temple || sample.section[1] >= chin) continue;
                    // The triangle sample is already in rendered coordinates.
                    // Translate its residual to the Grid sampling point before inversion.
                    appendConstraint(sample, edgeResidual[i]);
                }
                const auto initial = skinField.duplicate();
                const auto rhs = [&](Slice<Point2> field, bool target) {
                    Slice<Point2> result;
                    result.resize(field.size(),Point2{0.,0.});
                    for (const auto& constraint : constraints) {
                        const auto& sample = *constraint.sample;
                        Point2 residual = target ? constraint.displacement : Point2{0.,0.};
                        for (std::size_t j=0;j<3;++j)
                            for (std::size_t axis=0;axis<2;++axis)
                                residual[axis] -= sample.weights[j]*field[sample.vertices[j]][axis];
                        for (std::size_t j=0;j<3;++j) {
                            const auto vertex = sample.vertices[j];
                            if (!allowedSkin[vertex] || pinned[vertex]) continue;
                            for (std::size_t axis=0;axis<2;++axis)
                                result[vertex][axis] += sample.weights[j]*residual[axis];
                        }
                    }
                    constexpr double regularization = .12;
                    for (std::size_t i=0;i<field.size();++i)
                        for (std::size_t axis=0;axis<2;++axis)
                            result[i][axis] -= regularization*(field[i][axis]-(target ? initial[i][axis] : 0.));
                    preserveAnchors(result);
                    constrainJunction(result,{0.,0.});
                    return result;
                };
                const auto dot = [](Slice<Point2> a, Slice<Point2> b) {
                    double value = 0.;
                    for (std::size_t i=0;i<a.size();++i)
                        value += a[i][0]*b[i][0]+a[i][1]*b[i][1];
                    return value;
                };
                auto residual = rhs(skinField,true);
                auto direction = residual.duplicate();
                double norm = dot(residual,residual);
                for (unsigned pass=0;pass<80 && norm>1e-12;++pass) {
                    auto negativeProduct = rhs(direction,false);
                    const double denominator = -dot(direction,negativeProduct);
                    if (denominator <= 1e-12) break;
                    const double gain = norm/denominator;
                    for (std::size_t i=0;i<skinField.size();++i)
                        for (std::size_t axis=0;axis<2;++axis) {
                            skinField[i][axis] += gain*direction[i][axis];
                            residual[i][axis] += gain*negativeProduct[i][axis];
                        }
                    const double nextNorm = dot(residual,residual);
                    for (std::size_t i=0;i<direction.size();++i)
                        for (std::size_t axis=0;axis<2;++axis)
                            direction[i][axis] = residual[i][axis]+nextNorm/norm*direction[i][axis];
                    norm = nextNorm;
                }
            }
            return skinField;
        };
        auto skinField = fitSkin();
        if (side) for (std::size_t i=0; i<outline.size(); ++i) {
            const auto& sample = outline[i];
            const auto y = sample.section[1];
            if (!sample.mapped || y<=profile.temple || y>=chin) continue;
            const auto current = inheritedPoint(sample), residual = edgeResidual[i];
            const Point2 target{current[0]+residual[0],current[1]+residual[1]};
            ridgeSamples.append(record({{"target",point(target)},{"before",point(current)},
                {"section_y",Json(y)},{"ear_junction",Json(useHeadTemplate ? y==templateEarRow : seam && y==seamRow)},
                {"weights",array(Slice<double>{sample.weights[0],sample.weights[1],sample.weights[2]})},
                {"vertices",array(Slice<std::size_t>{sample.vertices[0],sample.vertices[1],sample.vertices[2]})}}));
        }
        if (measureReference && side) {
            for (std::size_t i=0;i<outline.size();++i) {
                const auto& sample = outline[i];
                if (!sample.mapped || sample.section[1]<=profile.temple || sample.section[1]>=chin) continue;
                for (std::size_t j=0;j<3;++j) {
                    const auto vertex = sample.vertices[j];
                    if (vertex < originalCount || sample.weights[j] < 1.-1e-7 ||
                        !allowedSkin[vertex] || pinned[vertex]) continue;
                    skinField[vertex] = unprojectResidual(skinWorld[vertex],edgeResidual[i]);
                }
            }
            constrainJunction(skinField,junctionDelta);
        }
        // Inversion and barycentric fitting can pull a contour sample back
        // through the original projected skin. Remove the contributing
        // residuals before saving, repeating until no changed sample enters.
        if (measureReference && !redFace.edges.empty()) {
            std::vector<bool> remove(skinWorld.size());
            bool updated;
            do {
                updated=false;
                std::vector<Point2> positions;
                positions.reserve(skinWorld.size());
                for (std::size_t i=0;i<skinWorld.size();++i) {
                    const auto p=skinWorld[i];
                    const auto delta=allowedSkin[i] && !pinned[i] ? skinField[i] : Point2{0.,0.};
                    const auto prior=projected(profile.frame.local(p));
                    positions.push_back(dynamic ? projected(profile.frame.local({p[0]+delta[0],p[1]+delta[1]})) :
                        Point2{prior[0]+delta[0],prior[1]+delta[1]});
                }
                for (std::size_t i=0;i<outline.size();++i) {
                    const auto& sample=outline[i];
                    if (!sample.mapped || sample.section[1]<=profile.temple || sample.section[1]>=chin) continue;
                    Point2 moved{0.,0.}, original{0.,0.};
                    for (std::size_t j=0;j<3;++j) {
                        const auto vertex=sample.vertices[j];
                        const auto prior=projected(profile.frame.local(skinWorld[vertex]));
                        for (std::size_t axis=0;axis<2;++axis) {
                            moved[axis]+=sample.weights[j]*positions[vertex][axis];
                            original[axis]+=sample.weights[j]*prior[axis];
                        }
                    }
                    if (std::hypot(moved[0]-original[0],moved[1]-original[1])<1e-6 ||
                        redFace.clearance(moved)>.01) continue;
                    for (const auto vertex : sample.vertices) {
                        if (remove[vertex] || !allowedSkin[vertex] || pinned[vertex] ||
                            (skinField[vertex][0]==0. && skinField[vertex][1]==0.)) continue;
                        remove[vertex]=true;
                        updated=true;
                    }
                }
                for (std::size_t i=0;i<remove.size();++i) if (remove[i]) skinField[i]={0.,0.};
            } while (updated);
        }
        double anchorError = 0;
        for (const auto constraint : anchorConstraints) {
            Point2 error{0., 0.};
            for (std::size_t j = 0; j < 3; ++j)
                for (std::size_t axis = 0; axis < 2; ++axis)
                    error[axis] += constraint.weights[j] * skinField[constraint.vertices[j]][axis];
            anchorError = std::max(anchorError, std::hypot(error[0], error[1]));
        }

        const auto& target = skinTarget;
        const auto& world = skinWorld;
        const auto& allowed = allowedSkin;
        const auto inverse = contracts::ngRigNumbers(read(target, "root_to_local_direction"));
        Slice<double> displacement;
        double maximum = 0;
        for (std::size_t i = 0; i < world.size(); ++i) {
            const auto field = skinField[i];
            Point2 localDelta{inverse[0] * field[0] + inverse[1] * field[1], inverse[2] * field[0] + inverse[3] * field[1]};
            if (!allowed[i] || pinned[i]) localDelta = Point2{0., 0.};
            for (auto& delta : localDelta) {
                enforce(std::isfinite(delta), "Nonfinite cheek residual", 818);
                delta = std::rint(delta * 1e5) / 1e5; maximum = std::max(maximum, std::abs(delta)); displacement.append(delta);
            }
        }
        const double inverseDet = inverse[0]*inverse[3]-inverse[1]*inverse[2];
        Slice<Point2> posed;
        for (std::size_t i=0;i<world.size();++i) {
            const Point2 delta{
                (inverse[3]*displacement[2*i]-inverse[1]*displacement[2*i+1])/inverseDet,
                (inverse[0]*displacement[2*i+1]-inverse[2]*displacement[2*i])/inverseDet};
            const auto parent = projected(profile.frame.local(world[i]));
            posed.append(dynamic ? projected(profile.frame.local(
                {world[i][0]+delta[0],world[i][1]+delta[1]})) :
                Point2{parent[0]+delta[0],parent[1]+delta[1]});
        }
        auto operation = record({{"part",read(target,"part")},{"key",read(key,"key")},
            {"values",array(displacement)},{"requested_cheek_values",array(displacement)},
            {"ridge_samples",Json(ridgeSamples)},{"neck_junction",neckJunction},
            {"allowed_vertices",array(allowed)},{"near_side",Json(side)}});
        double squaredFitError = 0., maximumFitError = 0.;
        for (const auto& sample : ridgeSamples) {
            const auto vertices = contracts::ngRigNumbers(read(sample,"vertices"));
            const auto weights = contracts::ngRigNumbers(read(sample,"weights"));
            const auto wanted = contracts::ngRigPoint(read(sample,"target"));
            Point2 actual{0.,0.};
            for (std::size_t j=0;j<3;++j)
                for (std::size_t axis=0;axis<2;++axis)
                    actual[axis] += weights[j]*posed[sourceControlIndex(vertices[j])][axis];
            const double error = std::hypot(actual[0]-wanted[0],actual[1]-wanted[1]);
            squaredFitError += error*error;
            maximumFitError = std::max(maximumFitError,error);
        }
        if (!ridgeSamples.empty()) {
            operation.sourceIndexAssignSlot("ridge_rms_error") = Json(std::sqrt(squaredFitError/ridgeSamples.size()));
            operation.sourceIndexAssignSlot("ridge_max_error") = Json(maximumFitError);
        }
        if (!measureReference) {
            Slice<Point2> baseField;
            for (std::size_t v=0; v<world.size(); ++v)
                baseField.append(Point2{
                    (inverse[3]*displacement[2*v]-inverse[1]*displacement[2*v+1])/inverseDet,
                    (inverse[0]*displacement[2*v+1]-inverse[2]*displacement[2*v])/inverseDet});
            jawKeys.push_back({poseKey,value,offsets,baseField,chin-.52*(chin-templateEarRow)});
            operations.append(operation);
            for (const auto& follower : faceFollowers) {
                const auto values=followerValues(follower,poseKey,offsets,baseField);
                operations.append(record({{"part",Json(follower.id)},{"key",read(key,"key")},
                    {"values",array(values)},{"kind",Json("face_surface")}}));
            }
        }
        if (measureReference) for (const auto& line : skinOutlines) {
            const auto local = contracts::ngRigNumbers(read(line,"root_to_local_direction"));
            Slice<double> values;
            for (const auto p : contracts::ngRigPoints(read(line,"world"))) {
                const auto q = profile.frame.local(p);
                Point2 delta{0.,0.};
                if (side && q[1]>profile.temple && q[1]<chin &&
                    std::abs(q[0]-edgeAt(q[1])) < .12*faceWidth) {
                    const double strength = 1.-smootherStep(
                        (std::abs(q[0]-edgeAt(q[1]))-.035*faceWidth)/(.085*faceWidth));
                    delta = unprojectResidual(p,{strength*curve(edgeRows,residualX,q[1]),
                        strength*curve(edgeRows,residualY,q[1])});
                }
                values.append(local[0]*delta[0]+local[1]*delta[1]);
                values.append(local[2]*delta[0]+local[3]*delta[1]);
            }
            operations.append(record({{"part",read(line,"part")},{"key",read(key,"key")},
                {"values",array(values)},{"kind",Json("skin_outline")}}));
        }
        std::vector<Point2> posedOutline;
        if (measureReference && side && !hairTargets.empty()) {
            for (std::size_t i : {std::size_t(0),std::size_t(1)}) {
                const auto append = [&](const ContourSample& sample) {
                    if (!sample.mapped) return;
                    Point2 p{0.,0.};
                    for (std::size_t j=0;j<3;++j)
                        for (std::size_t axis=0;axis<2;++axis)
                            p[axis] += sample.weights[j]*posed[sample.vertices[j]][axis];
                    posedOutline.push_back(profile.frame.local(p));
                };
                if (i==0) for (const auto& sample : contourSamples[i]) append(sample);
                else for (const auto& sample : contourSamples[i] | std::views::reverse) append(sample);
            }
        }
        const auto ridgeAtHeight = [&](double y, int exterior) -> std::optional<double> {
            std::optional<double> outer;
            for (std::size_t i=0;i<posedOutline.size();++i) {
                const auto& a = posedOutline[i];
                const auto& b = posedOutline[(i+1)%posedOutline.size()];
                if ((a[1]>y)==(b[1]>y)) continue;
                const double x = std::lerp(a[0],b[0],(y-a[1])/(b[1]-a[1]));
                if (!outer || exterior*(x-*outer)>0.) outer = x;
            }
            return outer;
        };
        if (measureReference) for (const auto& hair : hairTargets) {
            const double turnWeight = smootherStep((std::abs(value[0])-.5)/.5);
            if (!side || (turnWeight == 0. && hair.noseEdge.empty())) {
                Slice<double> zeros;
                zeros.resize(2*hair.vertices.size(),0.);
                operations.append(record({{"part",read(hair.target,"part")},{"key",read(key,"key")},
                    {"values",array(zeros)},{"kind",Json("hair_ridge")},{"band",Json(hairBand)}}));
                continue;
            }
            for (const auto& hairKey : keys) {
                if (read(hairKey,"grid")!=read(hair.target,"grid") || read(hairKey,"key")!=read(key,"key"))
                    continue;
                const auto hx = contracts::ngRigNumbers(read(hair.target,"xs"));
                const auto hy = contracts::ngRigNumbers(read(hair.target,"ys"));
                const auto frame = contracts::ngRigNumbers(read(hair.target,"parent_to_root"));
                const double det = frame[0]*frame[4]-frame[1]*frame[3];
                const auto baked = contracts::ngRigNumbers(read(hairKey,"offsets"));
                const auto local = contracts::ngRigNumbers(read(hair.target,"root_to_local_direction"));
                Slice<Point2> hairOffsets;
                for (std::size_t i=0;i<baked.size();i+=2)
                    hairOffsets.append(Point2{baked[i],baked[i+1]});
                const auto hairAt = [&](Point2 world) {
                    const auto q = controls_detail::gridSample(hairOffsets,hx,hy,
                        controls_detail::gridLocal(world,frame,det));
                    return Point2{world[0]+frame[0]*q[0]+frame[1]*q[1],
                                  world[1]+frame[3]*q[0]+frame[4]*q[1]};
                };
                const bool hairDynamic = contracts::ngRigGet(hair.target,
                    compat::RetainedString::fromStaticLiteral("grid_dynamic"),Json(false)).as_bool();
                double lift=0.;
                if (side && !hair.noseEdge.empty()) {
                    const auto anchor=profile.frame.local(composedPoint(*nose));
                    const double limit=anchor[1]-noseHalfHeight-
                        std::max(hair.noseClearance,.035*faceWidth);
                    for (const auto p : hair.noseEdge) {
                        const auto q=profile.frame.local(hairAt(p));
                        const double lateralWeight=1.-smootherStep((std::abs(q[0]-anchor[0])-.055*faceWidth)/(.055*faceWidth));
                        lift=std::max(lift,lateralWeight*(q[1]-limit));
                    }
                }
                Slice<double> values;
                for (const auto world : hair.vertices) {
                    const auto p = profile.frame.local(world);
                    const double center = profile.midline(p[1]);
                    const double halfWidth = side*(edgeAt(p[1])-center);
                    const double across = halfWidth > 1e-8 ?
                        smootherStep(side*(p[0]-center)/halfWidth) : 0.;
                    Point2 correction{0.,0.};
                    if (turnWeight>0. && hair.adjacent[sideIndex] && p[1]>profile.temple && p[1]<chin) {
                        const double edgeX = edgeAt(p[1]);
                        const double gap = side*(p[0]-edgeX);
                        // Widen the falloff to include the displacement needed
                        // to carry the exterior strand past the posed ridge.
                        const auto delta = Point2{curve(edgeRows,residualX,p[1]),curve(edgeRows,residualY,p[1])};
                        const Point2 neutralEdge{edgeX,p[1]};
                        const auto originalRidge = composedPoint(neutralEdge);
                        const auto originalHair = hairAt(world);
                        const double desiredGap = gap >= 0. ? std::min(gap,hairBand)*.2 : gap*.2;
                        const double posedGap = side*((originalHair[0]-originalRidge[0])*profile.frame.tangent[0]+
                            (originalHair[1]-originalRidge[1])*profile.frame.tangent[1]);
                        const double recovery = gap >= 0. ? std::max(0.,desiredGap-posedGap) : 0.;
                        const double band = hairBand+recovery+std::hypot(delta[0],delta[1]);
                        const double along = smootherStep((p[1]-profile.temple)/(.12*span))*
                            smootherStep((chin-p[1])/(.12*span));
                        const double weight = smootherStep(1.-std::abs(gap)/band)*along;
                        for (std::size_t axis=0;axis<2;++axis)
                            correction[axis] = weight*(delta[axis]+side*recovery*profile.frame.tangent[axis]);
                    }
                    const auto originalHair = hairAt(world);
                    if (turnWeight>0. && p[1]<chin && across > 0.) {
                        const auto candidate = profile.frame.local(
                            {originalHair[0]+correction[0],originalHair[1]+correction[1]});
                        const double gap = side*(p[0]-edgeAt(p[1]));
                        const auto ridge = ridgeAtHeight(candidate[1],side);
                        if (ridge && hair.adjacent[sideIndex] && gap >= -hairBand) {
                            const double clearance = side*(candidate[0]-*ridge);
                            const double weight = smootherStep(1.+gap/hairBand);
                            const double missing = weight*std::max(0.,.2*std::min(gap,hairBand)-clearance);
                            for (std::size_t axis=0;axis<2;++axis)
                                correction[axis] += side*missing*profile.frame.tangent[axis];
                        }
                    }
                    for (auto& delta : correction) delta *= across*turnWeight;
                    if (lift>0.) {
                        const double tip=(*nose)[1]-noseHalfHeight-hair.noseClearance;
                        const double weight=smootherStep(1.+(p[1]-tip)/(.20*faceWidth));
                        for (std::size_t axis=0;axis<2;++axis)
                            correction[axis] -= lift*weight*profile.frame.normal[axis];
                    }
                    if (hairDynamic && (correction[0]!=0. || correction[1]!=0.)) {
                        Point2 candidateWorld{world[0]+correction[0],world[1]+correction[1]};
                        for (unsigned iteration=0;iteration<12;++iteration) {
                            const auto actual = hairAt(candidateWorld);
                            for (std::size_t axis=0;axis<2;++axis)
                                candidateWorld[axis] += originalHair[axis]+correction[axis]-actual[axis];
                        }
                        correction = {candidateWorld[0]-world[0],candidateWorld[1]-world[1]};
                    }
                    values.append(local[0]*correction[0]+local[1]*correction[1]);
                    values.append(local[2]*correction[0]+local[3]*correction[1]);
                }
                operations.append(record({{"part",read(hair.target,"part")},{"key",read(key,"key")},
                    {"values",array(values)},{"kind",Json("hair_ridge")},{"band",Json(hairBand)}}));
                break;
            }
        }
        observations.append(record({{"part",read(target,"part")},{"key",read(key,"key")},{"near_side",Json(side)},
            {"near_depth_slope",Json(slope)},{"maximum_local_residual",Json(maximum)},
            {"feature_anchor_error",Json(anchorError)}}));
    }
    if (!measureReference && !jawKeys.empty() && !fittedMesh.empty()) {
        const std::size_t vertexCount = skinWorld.size();
        const std::size_t variableCount = jawKeys.size()*vertexCount;
        const bool dynamic = contracts::ngRigGet(skinTarget,
            compat::RetainedString::fromStaticLiteral("grid_dynamic"), Json(false)).as_bool();
        using Index = std::array<std::size_t,2>;
        std::map<Index,std::size_t> indices;
        std::array<std::vector<double>,2> axes;
        for (std::size_t i=0; i<jawKeys.size(); ++i) {
            const auto& key = jawKeys[i];
            indices.emplace(key.index,i);
            for (std::size_t axis=0; axis<2; ++axis) {
                axes[axis].resize(std::max(axes[axis].size(),key.index[axis]+1));
                axes[axis][key.index[axis]] = key.value[axis];
            }
        }
        struct Term { std::size_t index; double weight; };
        struct Row { std::vector<Term> terms; double gap; };
        struct SurfacePose {
            const SkinFollower* surface;
            std::vector<Point2> vertices;
            std::vector<const ContourSample*> samples;
        };
        struct JawPose {
            std::vector<Term> keys;
            Slice<Point2> offsets;
            Slice<Point2> base;
            std::vector<const ContourSample*> samples;
            std::vector<SurfacePose> surfaces;
            Point2 start;
            double width, height, slope;
            int side;
            double weight;
        };
        std::vector<std::size_t> movable;
        for (std::size_t v=0; v<vertexCount; ++v)
            if (!pinned[v] && profile.frame.local(skinWorld[v])[1] > std::lerp(profile.mouth,chin,.42))
                movable.push_back(v);
        std::vector<std::vector<double>> anchors;
        for (const auto& anchor : anchorConstraints) {
            std::vector<double> row(vertexCount);
            for (std::size_t j=0; j<3; ++j)
                if (std::ranges::binary_search(movable,anchor.vertices[j]))
                    row[anchor.vertices[j]] = anchor.weights[j];
            for (unsigned pass=0; pass<2; ++pass) for (const auto& basis : anchors) {
                const double dot = std::inner_product(row.begin(),row.end(),basis.begin(),0.);
                for (const auto v : movable) row[v] -= dot*basis[v];
            }
            const double norm = std::sqrt(std::inner_product(row.begin(),row.end(),row.begin(),0.));
            if (norm<1e-8) continue;
            for (const auto v : movable) row[v] /= norm;
            anchors.push_back(std::move(row));
        }
        const auto freeKey = [&](std::size_t k) { return std::abs(jawKeys[k].value[0])>1e-6; };
        const auto preserveAnchors = [&](std::vector<double>& field) {
            for (std::size_t k=0; k<jawKeys.size(); ++k) {
                if (!freeKey(k)) continue;
                for (const auto& anchor : anchors) {
                    double dot = 0.;
                    for (const auto v : movable) dot += field[k*vertexCount+v]*anchor[v];
                    for (const auto v : movable) field[k*vertexCount+v] -= dot*anchor[v];
                }
            }
        };
        std::vector<Row> smoothness;
        for (const auto& [index,key] : indices) {
            for (std::size_t axis=0; axis<2; ++axis) {
                if (index[axis]==0) continue;
                auto left=index, right=index;
                --left[axis];
                ++right[axis];
                const auto a=indices.find(left), b=indices.find(right);
                if (a==indices.end() || b==indices.end()) continue;
                // Penalize changes in velocity across a key; a linear motion is free.
                const double stepLeft=jawKeys[key].value[axis]-jawKeys[a->second].value[axis];
                const double stepRight=jawKeys[b->second].value[axis]-jawKeys[key].value[axis];
                if (stepLeft<=0. || stepRight<=0.) continue;
                const double ratio=stepLeft/(stepLeft+stepRight);
                for (const auto v : movable) {
                    Row row{{},0.};
                    for (const auto term : {Term{a->second,.55*(1.-ratio)},Term{key,-.55},
                            Term{b->second,.55*ratio}})
                        if (freeKey(term.index)) row.terms.push_back({term.index*vertexCount+v,term.weight});
                    if (!row.terms.empty()) smoothness.push_back(std::move(row));
                }
            }
        }

        std::vector<JawPose> poses;
        const auto project = [&](const JawPose& pose, Point2 p) {
            return controls_detail::projected(profile.frame.local(p),profile,matrix,determinant,pose.offsets,xs,ys);
        };
        const auto projectVertex = [&](const JawPose& pose, std::size_t v, double delta) {
            const auto world=skinWorld[v], base=pose.base[v];
            const Point2 shift{base[0]+delta*profile.frame.normal[0],base[1]+delta*profile.frame.normal[1]};
            const auto p=dynamic ? project(pose,{world[0]+shift[0],world[1]+shift[1]}) : project(pose,world);
            return profile.frame.local(dynamic ? p : Point2{p[0]+shift[0],p[1]+shift[1]});
        };
        const auto at = [](const ContourSample& sample, const std::vector<Point2>& vertices) {
            Point2 p{0.,0.};
            for (std::size_t j=0; j<3; ++j)
                for (std::size_t axis=0; axis<2; ++axis)
                    p[axis] += sample.weights[j]*vertices[sample.vertices[j]][axis];
            return p;
        };
        // A half-grid includes every saved key, every edge midpoint and
        // every cell center. Its terms use the same bilinear key weights.
        for (std::size_t x=0; x+1<2*axes[0].size(); ++x) {
            for (std::size_t y=0; y+1<2*axes[1].size(); ++y) {
                JawPose pose{};
                const Index low{x/2,y/2}, high{(x+1)/2,(y+1)/2};
                const double yaw=std::midpoint(axes[0][low[0]],axes[0][high[0]]);
                if (std::abs(yaw)<=1e-6) continue;
                pose.side=yaw < 0. ? 1 : -1;
                const std::size_t count=(high[0]-low[0]+1)*(high[1]-low[1]+1);
                pose.weight=1./std::sqrt(static_cast<double>(count));
                pose.offsets.resize(jawKeys.front().offsets.size(),Point2{0.,0.});
                pose.base.resize(vertexCount,Point2{0.,0.});
                double jawRow=0.;
                for (std::size_t a=low[0]; a<=high[0]; ++a)
                    for (std::size_t b=low[1]; b<=high[1]; ++b) {
                        const auto found=indices.find({a,b});
                        if (found==indices.end()) continue;
                        const auto k=found->second;
                        const double blend=1./static_cast<double>(count);
                        pose.keys.push_back({k,blend});
                        jawRow+=blend*jawKeys[k].jawRow;
                        for (std::size_t i=0; i<pose.offsets.size(); ++i)
                            for (std::size_t axis=0; axis<2; ++axis)
                                pose.offsets[i][axis]+=blend*jawKeys[k].offsets[i][axis];
                        for (std::size_t v=0; v<vertexCount; ++v)
                            for (std::size_t axis=0; axis<2; ++axis)
                                pose.base[v][axis]+=blend*jawKeys[k].base[v][axis];
                    }
                if (pose.keys.size()!=count) continue;
                const auto& contour=paintedContours[pose.side<0 ? 0 : 1];
                auto first=std::ranges::lower_bound(contour,jawRow,{},
                    [](const ContourSample& sample) { return sample.section[1]; });
                while (first!=contour.end() && !first->mapped) ++first;
                if (first==contour.end() || !contour.back().mapped) continue;
                auto upstream=first;
                while (upstream!=contour.begin() && (upstream->section[1]>jawRow-4.*step || !upstream->mapped))
                    --upstream;
                if (!upstream->mapped || upstream==first) continue;
                std::vector<Point2> raw, prepared;
                for (std::size_t v=0; v<vertexCount; ++v) {
                    raw.push_back(profile.frame.local(project(pose,skinWorld[v])));
                    prepared.push_back(projectVertex(pose,v,0.));
                }
                pose.start=at(*first,prepared);
                const auto tip=at(contour.back(),raw);
                const auto entry=at(*upstream,prepared);
                pose.width=pose.side*(pose.start[0]-tip[0]);
                pose.height=tip[1]-pose.start[1];
                const double lead=pose.side*(entry[0]-pose.start[0]);
                if (pose.width<=step || pose.height<=step || lead<=.25*step) continue;
                pose.slope=std::clamp((pose.start[1]-entry[1])*pose.width/lead,0.,3.*pose.height);
                for (auto it=first+1; it+1<contour.end(); ++it) {
                    if (!it->mapped) continue;
                    const auto before=at(*it,raw);
                    const double t=pose.side*(pose.start[0]-before[0])/pose.width;
                    if (t>0. && t<1.) pose.samples.push_back(&*it);
                }
                for (const auto& follower : faceFollowers) {
                    const auto& boundary=follower.lowerBoundary[pose.side<0 ? 0 : 1];
                    if (boundary.empty()) continue;
                    Slice<Point2> other;
                    other.resize(follower.grid.offsets.begin()->second.size(),Point2{0.,0.});
                    for (const auto blend : pose.keys) {
                        const auto& offsets=follower.grid.offsets.at(jawKeys[blend.index].index);
                        for (std::size_t i=0; i<other.size(); ++i)
                            for (std::size_t axis=0; axis<2; ++axis)
                                other[i][axis]+=blend.weight*offsets[i][axis];
                    }
                    SurfacePose surface{&follower,{},{}};
                    for (const auto& mapping : follower.samples)
                        surface.vertices.push_back(projectFollower(follower,mapping.section,other));
                    std::vector<Point2> reference;
                    for (const auto& mapping : follower.samples)
                        reference.push_back(profile.frame.local(projectSkin(mapping.section,pose.offsets)));
                    for (const auto& sample : boundary) {
                        if (profile.frame.local(sample.section)[1]<=jawRow) continue;
                        const auto p=at(sample,reference);
                        const double t=pose.side*(pose.start[0]-p[0])/pose.width;
                        if (t>0. && t<1.) surface.samples.push_back(&sample);
                    }
                    if (!surface.samples.empty()) pose.surfaces.push_back(std::move(surface));
                }
                if (!pose.samples.empty() || !pose.surfaces.empty()) poses.push_back(std::move(pose));
            }
        }
        const auto target = [](const JawPose& pose, double x) {
            const double t=std::clamp(pose.side*(pose.start[0]-x)/pose.width,0.,1.);
            const double u=1.-t;
            const double y=pose.start[1]+pose.height*t*t*(3.-2.*t)+pose.slope*t*u*u;
            const double slope=-pose.side*(6.*pose.height*t*u+pose.slope*u*(1.-3.*t))/pose.width;
            return Point2{y,slope};
        };
        const auto mainSamples=std::accumulate(poses.begin(),poses.end(),std::size_t{0},
            [](std::size_t count,const JawPose& pose) { return count+pose.samples.size(); });
        const auto secondarySamples=std::accumulate(poses.begin(),poses.end(),std::size_t{0},
            [](std::size_t count,const JawPose& pose) {
                for (const auto& surface : pose.surfaces) count+=surface.samples.size();
                return count;
            });
        constexpr double surfaceWeight=.5;
        const double weightedSamples=static_cast<double>(mainSamples)+square(surfaceWeight)*secondarySamples;
        std::vector<double> field(variableCount);
        const auto linearize = [&](const std::vector<double>& current, std::vector<Row>* rows) {
            double error=0.;
            for (const auto& pose : poses) {
                std::vector<double> displacement(vertexCount);
                std::vector<Point2> points(vertexCount), derivative(vertexCount,Point2{0.,0.});
                for (std::size_t v=0; v<vertexCount; ++v) {
                    for (const auto term : pose.keys)
                        displacement[v]+=term.weight*current[term.index*vertexCount+v];
                    const double delta=displacement[v];
                    points[v]=projectVertex(pose,v,delta);
                    if (rows && std::ranges::binary_search(movable,v)) {
                        if (dynamic) {
                            const auto next=projectVertex(pose,v,delta+.01);
                            const auto previous=projectVertex(pose,v,delta-.01);
                            derivative[v]={(next[0]-previous[0])/.02,(next[1]-previous[1])/.02};
                        } else {
                            derivative[v]={0.,1.};
                        }
                    }
                }
                const auto constrain = [&](Point2 p, double weight, auto addCoefficients) {
                    const auto guide=target(pose,p[0]);
                    const double invLength=1./std::hypot(1.,guide[1]);
                    const double gap=(guide[0]-p[1])*invLength;
                    error+=square(weight*gap);
                    if (!rows) return;
                    Row row{{},pose.weight*weight*gap};
                    const auto coefficient = [&](std::size_t v, Point2 tangent, double scale) {
                        if (!std::ranges::binary_search(movable,v)) return;
                        const double a=pose.weight*weight*scale*invLength*(tangent[1]-guide[1]*tangent[0]);
                        if (std::abs(a)<1e-10) return;
                        for (const auto term : pose.keys)
                            if (freeKey(term.index))
                                row.terms.push_back({term.index*vertexCount+v,term.weight*a});
                    };
                    addCoefficients(coefficient);
                    if (!row.terms.empty()) rows->push_back(std::move(row));
                };
                for (const auto* sample : pose.samples)
                    constrain(at(*sample,points),1.,[&](auto coefficient) {
                        for (std::size_t j=0; j<3; ++j) {
                            const auto v=sample->vertices[j];
                            coefficient(v,derivative[v],sample->weights[j]);
                        }
                    });
                for (const auto& surface : pose.surfaces) {
                    const auto& mappings=surface.surface->samples;
                    std::vector<Point2> posed, nativeGap, directions;
                    for (std::size_t v=0; v<mappings.size(); ++v) {
                        const auto& mapping=mappings[v];
                        const auto world=mapping.section;
                        auto base=fieldAt(mapping,pose.base);
                        double delta=0.;
                        if (mapping.mapped) for (std::size_t j=0; j<3; ++j)
                            delta+=mapping.weights[j]*displacement[mapping.vertices[j]];
                        for (std::size_t axis=0; axis<2; ++axis)
                            base[axis]+=delta*profile.frame.normal[axis];
                        const auto motion=skinMotion(world,base,pose.offsets);
                        const auto native=surface.vertices[v];
                        posed.push_back(profile.frame.local({native[0]+motion[0],native[1]+motion[1]}));
                        const auto ref=profile.frame.local(projectSkin(world,pose.offsets));
                        const auto own=profile.frame.local(native);
                        nativeGap.push_back({own[0]-ref[0],own[1]-ref[1]});
                        if (!rows) continue;
                        Point2 direction{0.,1.};
                        if (dynamic) {
                            const auto next=skinMotion(world,{base[0]+.01*profile.frame.normal[0],
                                base[1]+.01*profile.frame.normal[1]},pose.offsets);
                            const auto prev=skinMotion(world,{base[0]-.01*profile.frame.normal[0],
                                base[1]-.01*profile.frame.normal[1]},pose.offsets);
                            const auto a=profile.frame.local(next), b=profile.frame.local(prev);
                            direction={(a[0]-b[0])/.02,(a[1]-b[1])/.02};
                        }
                        directions.push_back(direction);
                    }
                    for (const auto* sample : surface.samples) {
                        const auto p=at(*sample,posed), gap=at(*sample,nativeGap);
                        // Preserve depth-derived offsets while fitting the
                        // painted outline on the layer's own triangle mesh.
                        constrain({p[0]-gap[0],p[1]-gap[1]},surfaceWeight,[&](auto coefficient) {
                            for (std::size_t j=0; j<3; ++j) {
                                const auto v=sample->vertices[j];
                                const auto& mapping=mappings[v];
                                if (!mapping.mapped) continue;
                                for (std::size_t n=0; n<3; ++n)
                                    coefficient(mapping.vertices[n],directions[v],
                                        sample->weights[j]*mapping.weights[n]);
                            }
                        });
                    }
                }
            }
            return error;
        };
        const double beforeError=linearize(field,nullptr);
        double currentError=beforeError;
        for (unsigned iteration=0; iteration<2 && weightedSamples>0.; ++iteration) {
            contracts::ngRigCheckpoint(context);
            std::vector<Row> rows;
            linearize(field,&rows);
            for (auto row : smoothness) {
                for (const auto term : row.terms) row.gap-=term.weight*field[term.index];
                rows.push_back(std::move(row));
            }
            const auto multiply = [&](const std::vector<double>& input, bool desired) {
                std::vector<double> output(variableCount);
                for (const auto& row : rows) {
                    double value=row.gap;
                    if (!desired) {
                        value=0.;
                        for (const auto term : row.terms) value+=term.weight*input[term.index];
                    }
                    for (const auto term : row.terms) output[term.index]+=term.weight*value;
                }
                for (std::size_t i=0; i<variableCount; ++i)
                    output[i]+=.18*(desired ? -field[i] : input[i]);
                preserveAnchors(output);
                return output;
            };
            std::vector<double> delta(variableCount);
            auto residual=multiply(delta,true), direction=residual;
            const auto dot=[](const auto& a,const auto& b) {
                return std::inner_product(a.begin(),a.end(),b.begin(),0.);
            };
            double norm=dot(residual,residual);
            for (unsigned pass=0; pass<80 && norm>1e-10; ++pass) {
                const auto product=multiply(direction,false);
                const double denominator=dot(direction,product);
                if (denominator<=1e-12) break;
                const double gain=norm/denominator;
                for (std::size_t i=0; i<variableCount; ++i) {
                    delta[i]+=gain*direction[i];
                    residual[i]-=gain*product[i];
                }
                const double next=dot(residual,residual);
                for (std::size_t i=0; i<variableCount; ++i)
                    direction[i]=residual[i]+(next/norm)*direction[i];
                norm=next;
            }
            auto candidate=field;
            bool accepted=false;
            for (const double gain : {1.,.5,.25}) {
                for (std::size_t i=0; i<variableCount; ++i) candidate[i]=field[i]+gain*delta[i];
                const double error=linearize(candidate,nullptr);
                if (error>=currentError) continue;
                field=std::move(candidate);
                currentError=error;
                accepted=true;
                break;
            }
            if (!accepted) break;
        }
        if (weightedSamples>0.) {
            const auto inverse=contracts::ngRigNumbers(read(skinTarget,"root_to_local_direction"));
            const Point2 localNormal{inverse[0]*profile.frame.normal[0]+inverse[1]*profile.frame.normal[1],
                inverse[2]*profile.frame.normal[0]+inverse[3]*profile.frame.normal[1]};
            Array adjusted;
            for (auto operation : operations) {
                const auto index=contracts::ngRigNumbers(read(operation,"key"));
                const auto k=indices.at({sourceControlIndex(index[0]),sourceControlIndex(index[1])});
                const auto id=contracts::ngRigUnsigned(read(operation,"part"));
                const auto old=contracts::ngRigNumbers(read(operation,"values"));
                Slice<double> values;
                operation=Json(operation.sourceObjectRef().duplicate());
                if (id==skin) {
                    Array allowed;
                    const auto prior=read(operation,"allowed_vertices").sourceArrayValue();
                    for (std::size_t v=0; v<vertexCount; ++v) {
                        const double delta=field[k*vertexCount+v];
                        for (std::size_t axis=0; axis<2; ++axis)
                            values.append(old[2*v+axis]+delta*localNormal[axis]);
                        allowed.append(Json(prior[v].as_bool() || std::abs(delta)>1e-10));
                    }
                    operation.sourceIndexAssignSlot("allowed_vertices")=allowed;
                    operation.sourceIndexAssignSlot("requested_cheek_values")=array(values);
                    operation.sourceObjectRef().erase("ridge_rms_error");
                    operation.sourceObjectRef().erase("ridge_max_error");
                } else {
                    const auto follower=std::ranges::find(faceFollowers,id,[](const auto& f) { return f.id; });
                    if (follower==faceFollowers.end()) {
                        adjusted.append(operation);
                        continue;
                    }
                    auto combined=jawKeys[k].base.duplicate();
                    for (const auto v : movable)
                        for (std::size_t axis=0; axis<2; ++axis)
                            combined[v][axis]+=field[k*vertexCount+v]*profile.frame.normal[axis];
                    values=followerValues(*follower,jawKeys[k].index,jawKeys[k].offsets,combined);
                }
                operation.sourceIndexAssignSlot("before_jaw")=record({{"values",read(operation,"values")}});
                operation.sourceIndexAssignSlot("values")=array(values);
                adjusted.append(operation);
            }
            operations=std::move(adjusted);
            jawFit=record({{"poses",Json(poses.size())},{"samples",Json(mainSamples+secondarySamples)},
                {"secondary_face_samples",Json(secondarySamples)},
                {"before_rms",Json(std::sqrt(beforeError/weightedSamples))},
                {"after_rms",Json(std::sqrt(currentError/weightedSamples))}});
        }
    }
    auto report = record({{"applicable", Json(true)}, {"mechanism", Json("alpha_near_cheek_inverse_grid")},
        {jawRidgeBlendOption, Json(baseJawRidgeBlend)}, {upwardJawRidgeBlendOption, Json(upwardJawRidgeBlend)},
        {"skin", Json(skin)}, {"operations", Json(operations)}, {"observations", Json(observations)}, {"skin_protected_vertices", array(pinned)},
        {"profile", record({{"origin", point(profile.frame.origin)}, {"tangent", point(profile.frame.tangent)},
            {"y", array(profile.y)}, {"left", array(profile.left)}, {"right", array(profile.right)}, {"temple_y", Json(profile.temple)},
            {"eye_y", Json(profile.eye)}, {"mouth_y", Json(profile.mouth)}})},
        {"program_sha256", read(program, "content_sha256")}, {"depth_angle_program_sha256", read(state, "depth_angle_program_sha256")},
        {"source_uv_program_sha256", read(state, "source_uv_program_sha256")}, {"source_sha256", read(state, "source_sha256")},
        {"visually_reviewed", Json(false)}});
    if (!measureReference) {
        report.sourceIndexAssignSlot("jaw_fit")=jawFit;
        Array surfaces;
        surfaces.append(Json(skin));
        for (const auto& follower : faceFollowers) surfaces.append(Json(follower.id));
        report.sourceIndexAssignSlot("face_surfaces")=surfaces;
        report.sourceIndexAssignSlot("classified_face_surfaces")=classifiedFaceSurfaces;
    }
    return report;
}

Json ngRigCompileCheekCorrections(Json state, Json program, std::shared_ptr<framework::AutoRigTaskContext> context) {
    if (const auto applied=state.sourceObjectRef().if_contains("fitted_face_grid"); applied && applied->as_bool()) {
        // The grid transports the material chart. Only skin artwork stretches
        // into the newly visible side of the rotated head.
        const auto surface=read(program,"head_fitted_surface");
        const auto skin=read(surface,"skin_part");
        std::vector<Point3> shell;
        for (const auto& row : read(surface,"points").sourceArrayValue()) {
            const auto p=contracts::ngRigNumbers(row);
            shell.push_back({p[0],p[1],p[2]});
        }
        const auto painted=contracts::ngRigPoints(read(surface,"painted_rim"));
        const auto center=shell[(head_surface_reference::faceFirst+head_surface_reference::faceLast)/2*
            head_surface_reference::columns+head_surface_reference::faceColumns/2];
        // Register the lower face in the fitted head frame. Its painted chin
        // turns with the mandibular surface, not with a ray on a flat XY card.
        constexpr auto columns=head_surface_reference::columns;
        constexpr auto mid=head_surface_reference::faceColumns/2;
        std::size_t lipRow=head_surface_reference::faceFirst;
        for (std::size_t r=lipRow+1;r<head_surface_reference::faceLast;++r)
            if (std::abs(head_surface::standardPoint(r,mid)[1]-head_surface_reference::mouthY)<
                std::abs(head_surface::standardPoint(lipRow,mid)[1]-head_surface_reference::mouthY)) lipRow=r;
        const auto lip=shell[lipRow*columns+mid],chin=shell[head_surface_reference::faceLast*columns+mid];
        const double jx=chin[0]-lip[0],jy=chin[1]-lip[1],jawLength2=jx*jx+jy*jy;
        std::map<std::uint64_t,Json> materials;
        for (const auto& m : read(state,"materials").sourceArrayValue())
            materials[contracts::ngRigUnsigned(read(m,"uuid"))]=m;
        Array operations;
        for (const auto& target : read(state,"targets").sourceArrayValue()) {
            const auto part=read(target,"part");
            const auto& m=materials.at(contracts::ngRigUnsigned(part));
            const auto shaded=m.sourceObjectRef().if_contains("semantic_source");
            if (read(target,"role").as_string().view()!="face" &&
                (!shaded || shaded->as_string().view()!="translucent_face_shading")) continue;
            const auto xs=contracts::ngRigNumbers(read(target,"xs")),ys=contracts::ngRigNumbers(read(target,"ys"));
            const auto f=contracts::ngRigNumbers(read(target,"parent_to_root"));
            const auto local=contracts::ngRigNumbers(read(target,"root_to_local_direction"));
            const double det=f[0]*f[4]-f[1]*f[3];
            const auto vertices=contracts::ngRigPoints(read(target,"world"));
            const auto dynamic=contracts::ngRigGet(target,
                compat::RetainedString::fromStaticLiteral("grid_dynamic"),Json(false)).as_bool();
            std::vector<Point3> mandibular;
            std::vector<double> jawWeights;
            for (const auto p : vertices) {
                const double along=((p[0]-lip[0])*jx+(p[1]-lip[1])*jy)/std::max(jawLength2,1e-9);
                const double weight=head_surface::ease(along/.75);
                jawWeights.push_back(weight);
                mandibular.push_back({p[0],p[1],weight>0. ? head_surface::frontDepthAt(shell,p) : 0.});
            }
            for (const auto& key : read(state,"native_head_keys").sourceArrayValue()) {
                if (read(key,"grid")!=read(target,"grid")) continue;
                contracts::ngRigCheckpoint(context);
                Slice<double> values;
                const auto angle=contracts::ngRigPoint(read(key,"value"));
                if (angle[0]==0. && angle[1]==0.) values.resize(vertices.size()*2,0.);
                else {
                    const auto unpack=[](const Json& j) {
                        const auto flat=contracts::ngRigNumbers(j);
                        Slice<Point2> field;
                        for (std::size_t i=0;i<flat.size();i+=2) field.append(Point2{flat[i],flat[i+1]});
                        return field;
                    };
                    const auto grid=unpack(read(key,"offsets"));
                    const auto projection=contracts::ngRigNumbers(read(key,"projection"));
                    const std::span<const double> matrix(projection.data(),projection.size());
                    const auto flat=[&](Point2 p){return head_surface::project({p[0],p[1],center[2]},matrix);};
                    const auto origin=head_surface::project(center,matrix);
                    std::vector<Point2> artwork,solid;
                    for (auto p : painted) artwork.push_back(flat(p));
                    for (auto p : shell) solid.push_back(head_surface::project(p,matrix));
                    const auto source=head_surface::paintedOutline(artwork,origin);
                    const auto destination=head_surface::meshOutline(solid,origin);
                    const auto forehead=head_surface::facialChartOutline(solid,origin);
                    const auto crown=shell[head_surface_reference::faceFirst*columns+mid];
                    const double axisX=center[0]-crown[0],axisY=center[1]-crown[1];
                    const double axisLength2=std::max(1e-9,axisX*axisX+axisY*axisY);
                    enforce(source.complete() && destination.complete(),"Incomplete projected skin outline",__LINE__);
                    const auto pose=[&](Point2 p,const Slice<Point2>& field) {
                        const auto off=controls_detail::gridSample(field,xs,ys,controls_detail::gridLocal(p,f,det));
                        return Point2{p[0]+f[0]*off[0]+f[1]*off[1],p[1]+f[3]*off[0]+f[4]*off[1]};
                    };
                    for (std::size_t i=0;i<vertices.size();++i) {
                        const auto rest=vertices[i];
                        const auto base=flat(rest);
                        const double x=base[0]-origin[0],y=base[1]-origin[1];
                        const double direction=std::atan2(y,x),radius=source.at(direction);
                        // The hair volume includes the top and back of the skull. Carry
                        // the painted crown on the face chart, fading into the exposed
                        // side of the solid toward the temple.
                        const double along=((rest[0]-crown[0])*axisX+(rest[1]-crown[1])*axisY)/axisLength2;
                        const double paintedRadius=forehead.at(direction);
                        const double extent=paintedRadius>0. ? std::lerp(paintedRadius,
                            destination.at(direction),head_surface::ease(along)) : destination.at(direction);
                        const double factor=extent/radius;
                        const Point2 boundaryMap{origin[0]+factor*x,origin[1]+factor*y};
                        const auto material=pose(rest,grid);
                        const double blend=head_surface::ease(std::hypot(x,y)/radius);
                        Point2 wanted{std::lerp(material[0],boundaryMap[0],blend),
                            std::lerp(material[1],boundaryMap[1],blend)};
                        if (jawWeights[i]>0.) {
                            const auto jaw=head_surface::project(mandibular[i],matrix);
                            // Depth determines which direction this material occupies
                            // after turning. Extend its rim onto the visible side of the
                            // solid in that direction, carrying the original edge padding.
                            const double angle=std::atan2(jaw[1]-origin[1],jaw[0]-origin[0]);
                            const double extent=destination.at(angle)*std::hypot(x,y)/radius;
                            const Point2 rim{origin[0]+extent*std::cos(angle),origin[1]+extent*std::sin(angle)};
                            for (std::size_t axis=0;axis<2;++axis) {
                                const double projected=std::lerp(jaw[axis],rim[axis],blend);
                                wanted[axis]=std::lerp(wanted[axis],projected,jawWeights[i]);
                            }
                        }
                        if (!dynamic) {
                            // Static grids sample at the unmodified rest vertex.
                            const double dx=wanted[0]-material[0],dy=wanted[1]-material[1];
                            values.append(local[0]*dx+local[1]*dy);values.append(local[2]*dx+local[3]*dy);
                            continue;
                        }
                        auto q=rest;
                        // Invert the dynamic grid (including its clamped
                        // exterior) so the residual is expressed before it.
                        for (auto seed : {rest,wanted}) {
                            auto v=seed;
                            for (unsigned i=0;i<30;++i) {
                                const auto at=pose(v,grid);
                                const Point2 err{wanted[0]-at[0],wanted[1]-at[1]};
                                const auto before=pose(q,grid);
                                const double norm=std::hypot(err[0],err[1]);
                                if (norm<std::hypot(wanted[0]-before[0],wanted[1]-before[1])) q=v;
                                if (norm<1e-4) break;
                                constexpr double h=.01;
                                const auto dx=pose({v[0]+h,v[1]},grid),dy=pose({v[0],v[1]+h},grid);
                                const double a=(dx[0]-at[0])/h,b=(dy[0]-at[0])/h,c=(dx[1]-at[1])/h,e=(dy[1]-at[1])/h;
                                const double jac=a*e-b*c;
                                const Point2 step=std::abs(jac)>1e-7 ? Point2{(e*err[0]-b*err[1])/jac,(a*err[1]-c*err[0])/jac} : err;
                                bool moved=false;
                                for (double scale=1.;scale>=1./64.;scale*=.5) {
                                    const Point2 next{v[0]+scale*step[0],v[1]+scale*step[1]};
                                    const auto test=pose(next,grid);
                                    if (std::hypot(wanted[0]-test[0],wanted[1]-test[1])<norm) { v=next; moved=true; break; }
                                }
                                if (!moved) break;
                            }
                            const auto result=pose(q,grid);
                            if (std::hypot(wanted[0]-result[0],wanted[1]-result[1])<1e-4) break;
                        }
                        const double dx=q[0]-rest[0],dy=q[1]-rest[1];
                        values.append(local[0]*dx+local[1]*dy);values.append(local[2]*dx+local[3]*dy);
                    }
                }
                operations.append(record({{"part",part},{"key",read(key,"key")},{"values",array(values)},{"kind",Json("face_surface")}}));
            }
        }
        auto report=record({{"applicable",true},{"skin",skin},{"operations",operations},{"mechanism",Json("fitted_face_grid")}});
        report.sourceIndexAssignSlot("content_sha256")=core::settings::SettingsString(contracts::ngRigDigest(report));
        return report;
    }
    const auto original = compileCheekCorrections(state, program, context, true);
    if (!read(original,"applicable").as_bool()) return original;
    auto report = compileCheekCorrections(state, program, context, false);
    auto operations = read(report,"operations").sourceArrayValue().duplicate();
    for (const auto& operation : read(original,"operations").sourceArrayValue())
        operations.append(operation);
    report.sourceIndexAssignSlot("operations") = operations;
    report.sourceIndexAssignSlot("content_sha256") = core::settings::SettingsString(contracts::ngRigDigest(report));
    return report;
}

} // namespace nijigenerate::autorig::deterministic::controls
