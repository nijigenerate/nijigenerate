#include "controls.hpp"
#include "controls_dependencies.hpp"
#include "controls_displacement.hpp"
#include "controls_mouth_limits.hpp"
#include "controls_profile.hpp"
#include "controls_blink.hpp"
#include "geometry.hpp"
#include "detail/physics.hpp"
#include <nijigenerate/compat/throwable.hpp>
#include <nijigenerate/compat/phobos_string_hash.hpp>
#include <nijigenerate/io/imageexport_case.hpp>
#include <common/resource_key_map.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <limits>
#include <numeric>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace nijigenerate::autorig::deterministic::controls {
namespace {
using Json = core::settings::SettingsJsonValue;
using Array = core::settings::SettingsJsonArray;
using Object = core::settings::SettingsJsonObject;
using Point2 = contracts::Point2;
using controls_detail::Frame;
using controls_detail::readControlMap;
template<class T> using Slice = compat::Slice<T>;
template<std::size_t N> compat::RetainedStringSlice literal(const char (&value)[N]) {
    return compat::RetainedString::fromStaticLiteral(value);
}
struct IdHash {
    std::size_t operator()(std::uint64_t value) const noexcept {
        constexpr auto shift = sizeof(std::size_t) < sizeof(value) ? sizeof(std::size_t) * 8 : 0;
        return static_cast<std::size_t>(value ^ (shift ? value >> shift : 0));
    }
};
struct StringHash {
    std::size_t operator()(const std::string& value) const noexcept {
        return compat::ngPhobosStringHash(value);
    }
};
template<class V> using IdMap = nicxlive::core::common::ResourceKeyMap<std::uint64_t, V,
    IdHash, std::equal_to<std::uint64_t>>;
using EyeMap = nicxlive::core::common::ResourceKeyMap<std::string, Frame,
    StringHash, std::equal_to<std::string>>;

Json read(Json value, std::string_view key) { return value.sourceIndexValue(key); }
std::string string(Json value) { return std::string(value.as_string().view()); }
Json record(std::initializer_list<std::pair<const char*, Json>> values) {
    Object result;
    for (const auto& [key, value] : values) result[key] = value;
    return Json(result);
}
Json numbers(Slice<double> values) {
    Array result;
    for (const double value : values) result.append(Json(value));
    return Json(result);
}
Json point(Point2 value) { return Json(Array{Json(value[0]), Json(value[1])}); }
Json key(std::size_t x, std::size_t y) { return Json(Array{Json(x), Json(y)}); }
template<std::size_t N>
void enforce(bool condition, const char (&message)[N], std::size_t line) {
    if (!condition) throw compat::ThrowableException(contracts::detail::copyContractMessage(std::string_view(message,N-1)),
        compat::RetainedString::fromStaticLiteral("source/nijigenerate/autorig/deterministic/controls.d"), line);
}
double clamp(double value, double lower, double upper) {
    if (value < lower) return lower;
    if (value > upper) return upper;
    return value;
}
double percentile(Slice<double> values, double fraction) {
    return controls_detail::percentile(std::span<const double>(values.data(), values.size()), fraction);
}
double sample(controls_detail::Profile& profile, Slice<double> values, double x) {
    return profile.sample(std::span<const double>(values.data(), values.size()), x);
}
std::string lower(Json value) {
    return io::imageexport::detail::lowerExtension(value.as_string().view());
}
std::string feature(Json material) {
    if (const auto* classified = material.sourceObjectRef().if_contains("feature")) {
        auto kind = string(*classified);
        return kind.starts_with("mouth") ? "mouth" : kind;
    }
    auto name = lower(read(material, "name"));
    std::replace(name.begin(), name.end(), '-', '_');
    std::replace(name.begin(), name.end(), ':', '_');
    const compat::RetainedString retainedName(std::move(name));
    const std::pair<const char*, compat::RetainedStringSlice> patterns[]{
        {"sclera", compat::RetainedString::fromStaticLiteral("(sclera|eye_white)")},
        {"iris", compat::RetainedString::fromStaticLiteral("(iris|pupil)")},
        {"upper", compat::RetainedString::fromStaticLiteral("(lash_upper|upper_lash|upper_lid)")},
        {"lower", compat::RetainedString::fromStaticLiteral("(lash_lower|lower_lash|lower_lid)")},
        {"corner", compat::RetainedString::fromStaticLiteral("(eye_corner|canthus)")},
        {"fold", compat::RetainedString::fromStaticLiteral("(lid_fold|eyelid_fold)")},
        {"brow", compat::RetainedString::fromStaticLiteral("(brow|eyebrow)")},
        {"mouth", compat::RetainedString::fromStaticLiteral("(mouth|lip|tongue|teeth)")}};
    for (const auto& [kind, pattern] : patterns)
        if (physics::detail::physicsRegexSearch(compat::RetainedStringSlice(retainedName), pattern)) return kind;
    return "";
}
} // namespace

Json ngRigCompileControls(Json state, std::shared_ptr<framework::AutoRigTaskContext> context) {
    auto materials = read(state, "materials").as_array(), targets = read(state, "targets").as_array();
    IdMap<Json> materialById;
    for (const auto material : materials) materialById[contracts::ngRigUnsigned(read(material, "uuid"))] = material;
    const auto apertureSurface = [&](Json material) {
        if (feature(material)!="sclera") return false;
        const auto* receiver=material.sourceObjectRef().if_contains("receiver");
        if (!receiver) return true;
        const auto host=materialById.find(contracts::ngRigUnsigned(*receiver));
        return host==materialById.end() || feature(host->second)!="sclera";
    };
    const auto supports = [&](std::string_view kind, std::string_view side, bool landmarks = false) {
        Slice<Point2> points;
        for (const auto target : targets) {
            auto material = readControlMap(materialById, contracts::ngRigUnsigned(read(target, "part")), 205);
            if (kind=="sclera" && !apertureSurface(material)) continue;
            if (feature(material) == kind && (side.empty() || read(target, "side").as_string().view() == side)) {
                const auto* landmark = material.sourceObjectRef().if_contains("landmark_cloud");
                points.append(contracts::ngRigPoints(!landmarks || landmark == nullptr ?
                    read(material, "cloud") : *landmark));
            }
        }
        return points;
    };
    EyeMap eyes;
    for (const auto* side : {"R", "L"}) {
        auto white = supports("sclera", side, true);
        if (!white.empty()) eyes[side] = controls_detail::eyeFrame(white);
    }
    IdMap<bool> sharedBrows;
    if (eyes.size() == 2) for (const auto target : targets) {
        auto material = readControlMap(materialById, contracts::ngRigUnsigned(read(target, "part")), 220);
        if (feature(material) != "brow") continue;
        std::size_t right = 0, left = 0;
        auto cloud = contracts::ngRigPoints(read(material, "cloud"));
        for (const auto p : cloud) {
            const auto distance = [p](Frame eye) {
                const double x = p[0] - eye.origin[0], y = p[1] - eye.origin[1];
                return x * x + y * y;
            };
            if (distance(readControlMap(eyes, "R", 225)) <= distance(readControlMap(eyes, "L", 225))) ++right;
            else ++left;
        }
        if (right >= cloud.size() * .05 && left >= cloud.size() * .05)
            sharedBrows[contracts::ngRigUnsigned(read(target, "part"))] = true;
    }
    Array mechanisms, masks;
    bool splitMouth=false;
    std::uint64_t apertureId=0;
    const auto mechanism = [&](std::string name, Slice<double> xs, Slice<double> ys,
        Slice<std::string> features, std::string side, Frame frame, auto displacement) {
        Array operations;
        for (const auto target : targets) {
            auto material = readControlMap(materialById, contracts::ngRigUnsigned(read(target, "part")), 234);
            auto kind = feature(material);
            bool selected = false;
            for (const auto& candidate : features) if (candidate == kind) selected = true;
            const bool sharedBrow = kind == "brow" && sharedBrows.contains(contracts::ngRigUnsigned(read(target, "part")));
            if (!selected || (!side.empty() && read(target, "side").as_string().view() != side && !sharedBrow)) continue;
            auto positions = contracts::ngRigPoints(read(target, "world"));
            auto matrix = contracts::ngRigNumbers(read(target, "root_to_local_direction"));
            enforce(matrix.size() == 4, "Missing native facial frame transform", 240);
            Array keys;
            for (std::size_t y = 0; y < ys.size(); ++y) for (std::size_t x = 0; x < xs.size(); ++x) {
                const double vy = ys[y], vx = xs[x];
                contracts::ngRigCheckpoint(context);
                Slice<double> offsets;
                for (const auto p : positions) {
                    auto d = displacement(kind, frame.local(p), vx, vy, material);
                    if (sharedBrow) {
                        auto other = readControlMap(eyes, side == "R" ? "L" : "R", 248).origin;
                        Point2 axis{frame.origin[0] - other[0], frame.origin[1] - other[1]};
                        const double distance = std::sqrt(axis[0] * axis[0] + axis[1] * axis[1]);
                        for (auto& value : axis) value /= distance;
                        const Point2 midpoint{(frame.origin[0] + other[0]) / 2, (frame.origin[1] + other[1]) / 2};
                        const double weight = clamp(.5 + 2 * ((p[0] - midpoint[0]) * axis[0] +
                            (p[1] - midpoint[1]) * axis[1]) / distance, 0., 1.);
                        for (auto& value : d) value *= weight;
                    }
                    const Point2 world{d[0] * frame.tangent[0] + d[1] * frame.normal[0],
                        d[0] * frame.tangent[1] + d[1] * frame.normal[1]};
                    offsets.append(matrix[0] * world[0] + matrix[1] * world[1]);
                    offsets.append(matrix[2] * world[0] + matrix[3] * world[1]);
                }
                const bool collapsedAperture = (name.ends_with("::Blink") && kind == "sclera" && vx == 1.) ||
                    (splitMouth && name=="Mouth::Open" && vx==-1. &&
                     contracts::ngRigUnsigned(read(target,"part"))==apertureId);
                if (!collapsedAperture) {
                    try {
                        // The vertical constraint is anatomical, not the Part's Y axis.
                        // A tilted mouth can be infeasible if its normal is frozen in X.
                        const double determinant = matrix[0]*matrix[3]-matrix[1]*matrix[2];
                        enforce(std::abs(determinant)>1e-12, "Singular local control frame", 256);
                        const std::array<double,4> a{
                            (frame.tangent[0]*matrix[3]-frame.tangent[1]*matrix[2])/determinant,
                            (-frame.tangent[0]*matrix[1]+frame.tangent[1]*matrix[0])/determinant,
                            (frame.normal[0]*matrix[3]-frame.normal[1]*matrix[2])/determinant,
                            (-frame.normal[0]*matrix[1]+frame.normal[1]*matrix[0])/determinant};
                        Slice<Point2> rest;
                        Slice<double> requested;
                        for (auto p : contracts::ngRigPoints(read(read(target,"mapping"),"vertices")))
                            rest.append(Point2{a[0]*p[0]+a[1]*p[1],a[2]*p[0]+a[3]*p[1]});
                        for (std::size_t i=0;i<offsets.size();i+=2) {
                            requested.append(a[0]*offsets[i]+a[1]*offsets[i+1]);
                            requested.append(a[2]*offsets[i]+a[3]*offsets[i+1]);
                        }
                        const auto projected = ngRigProjectControlOrientation(rest,
                            read(read(target,"mapping"),"triangles"), requested, context);
                        const double inverse = 1/(a[0]*a[3]-a[1]*a[2]);
                        for (std::size_t i=0;i<offsets.size();i+=2) {
                            offsets[i]=(a[3]*projected[i]-a[1]*projected[i+1])*inverse;
                            offsets[i+1]=(-a[2]*projected[i]+a[0]*projected[i+1])*inverse;
                        }
                    }
                    catch (const compat::ThrowableException& error) {
                        const auto message = name + " / " + string(read(material,"name")) +
                            " key(" + std::to_string(x) + "," + std::to_string(y) + "): " + std::string(error.msg.view());
                        throw compat::ThrowableException(contracts::detail::copyContractMessage(message), error.file, error.line);
                    }
                }
                for (auto& offset : offsets) offset = std::round(offset * 100000) / 100000;
                if (!collapsedAperture) (void) geometry::ngRigTriangleMinimumRatio(
                    contracts::ngRigPoints(read(read(target, "mapping"), "vertices")),
                    read(read(target, "mapping"), "triangles"), offsets);
                if (vx == 0 && vy == 0) for (const double offset : offsets)
                    enforce(std::abs(offset) <= 1e-8, "Local control changed the neutral pose", 267);
                keys.append(record({{"key", key(x, y)}, {"offsets", numbers(offsets)}}));
            }
            operations.append(record({{"part", read(target, "part")}, {"keys", Json(keys)}}));
        }
        if (!operations.empty()) mechanisms.append(record({{"name", Json(name)}, {"axisX", numbers(xs)},
            {"axisY", numbers(ys)}, {"operations", Json(operations)}}));
    };
    if (contracts::ngRigString(state, literal("kind"), literal("humanoid")).view() == "local") {
        Slice<Point2> support;
        for (const auto target : targets)
            support.append(contracts::ngRigPoints(read(readControlMap(materialById,
                contracts::ngRigUnsigned(read(target, "part")), 277), "cloud")));
        auto localFrame = controls_detail::frame(support);
        Point2 mean{0., 0.};
        for (const auto p : support) { mean[0] += p[0] / support.size(); mean[1] += p[1] / support.size(); }
        localFrame.origin = mean;
        double minimum = std::numeric_limits<double>::infinity(), maximum = -std::numeric_limits<double>::infinity();
        for (const auto p : support) {
            const double x = localFrame.local(p)[0];
            minimum = std::min(minimum, x); maximum = std::max(maximum, x);
        }
        localFrame.width = std::max(1e-8, maximum - minimum);
        Slice<std::string> features;
        for (const auto target : targets) features.append(feature(readControlMap(materialById,
            contracts::ngRigUnsigned(read(target, "part")), 286)));
        mechanism("Local::Bend", {-1., -.5, 0., .5, 1.}, {-1., 0., 1.}, features, "", localFrame,
            [&](std::string_view, Point2 p, double x, double y, Json) {
                return controls_detail::localBendDisplacement(p, x, y, localFrame);
            });
    }
    for (const std::string side : {"R", "L"}) {
        auto white = supports("sclera", side);
        if (white.empty()) continue;
        auto eye = readControlMap(eyes, side, 300);
        auto aperture = controls_detail::profile(white, eye);
        auto upper = supports("upper", side), lowerSupport = supports("lower", side);
        auto upperContact = aperture.upper.duplicate(), lowerContact = aperture.lower.duplicate();
        std::uint64_t whiteOwner = 0;
        for (const auto target : targets) if (read(target, "side").as_string().view() == side &&
                apertureSurface(readControlMap(materialById, contracts::ngRigUnsigned(read(target, "part")), 305))) {
            whiteOwner = contracts::ngRigUnsigned(read(target, "part")); break;
        }
        auto downClose = controls_detail::contactProfile(
            contracts::ngRigPoints(read(readControlMap(materialById, whiteOwner, 306), "cloud")), eye, true);
        Slice<double> flatClose, expressionOffset, smileClose;
        for (std::size_t i = 0; i < downClose.size(); ++i) {
            const double down = downClose[i];
            // The eye frame already carries the observed canthus inclination.
            // Unequal lower-rim thickness at its ends must not tilt it again.
            const double flat = (downClose[0] + downClose[downClose.size() - 1]) / 2;
            flatClose.append(flat); expressionOffset.append(.3 * (down - flat)); smileClose.append(flat - .3 * (down - flat));
        }
        smileClose = controls_detail::endpointCubic(smileClose);
        bool hasReference = false;
        Point2 reference;
        if (eyes.size() == 2) { reference = readControlMap(eyes, side == "R" ? "L" : "R", 316).origin; hasReference = true; }
        else {
            auto mouthSupport = supports("mouth", "");
            if (!mouthSupport.empty()) { reference = controls_detail::frame(mouthSupport).origin; hasReference = true; }
        }
        const auto raiseInnerCorner = [&](bool innerLeft) {
            for (std::size_t i = 0; i < smileClose.size(); ++i) {
                const double t = static_cast<double>(i) / (smileClose.size() - 1);
                const double factor = innerLeft ? 1 - t : t;
                smileClose[i] += eye.width * .08 * (factor * factor * factor);
            }
        };
        if (hasReference) raiseInnerCorner(eye.local(reference)[0] < 0);
        bool upperContainsLower = false;
        struct LidReturn {
            double inner = std::numeric_limits<double>::infinity();
            double tip = -std::numeric_limits<double>::infinity();
            std::size_t inwardSamples = 0;
        };
        std::array<LidReturn, 2> returns{};
        std::uint64_t upperOwner = 0;
        double bestContact = std::numeric_limits<double>::infinity();
        for (const auto target : targets) if (read(target, "side").as_string().view() == side &&
                feature(readControlMap(materialById, contracts::ngRigUnsigned(read(target, "part")), 331)) == "upper") {
            auto cloud = contracts::ngRigPoints(read(readControlMap(materialById,
                contracts::ngRigUnsigned(read(target, "part")), 332), "cloud"));
            double score = 0.;
            // Prefer a surface that continuously meets the opening, regardless
            // of its layer name, size, opacity or disconnected shadow islands.
            for (std::size_t i = 0; i < aperture.axis.size(); ++i) {
                double distance = eye.width;
                for (const auto p : cloud) {
                    const auto q = eye.local(p);
                    distance = std::min(distance, std::hypot(q[0] - aperture.axis[i], q[1] - aperture.upper[i]));
                }
                score += distance;
            }
            if (score < bestContact) { bestContact = score; upperOwner = contracts::ngRigUnsigned(read(target, "part")); }
        }
        if (upperOwner) {
            Slice<Point2> above, below;
            double low = std::numeric_limits<double>::infinity(), high = -std::numeric_limits<double>::infinity();
            for (const auto original : contracts::ngRigPoints(read(readControlMap(materialById, upperOwner, 339), "cloud"))) {
                const auto p = eye.local(original);
                const double middle = (sample(aperture, aperture.upper, p[0]) + sample(aperture, aperture.lower, p[0])) / 2;
                if (p[1] <= middle) above.append(original);
                else {
                    const double x = std::abs(p[0]);
                    if (x <= eye.width / 2) {
                        below.append(original);
                        low = std::min(low, p[0]);
                        high = std::max(high, p[0]);
                    }
                    // A return wraps around the white and comes back inside
                    // the canthus below its chord. Outward lash tips do not.
                    if (p[1] > 0. && x >= eye.width * .25 && x <= eye.width * .75) {
                        auto& edge = returns[p[0] > 0];
                        edge.inner = std::min(edge.inner, x);
                        edge.tip = std::max(edge.tip, p[1]);
                        if (x <= eye.width / 2) ++edge.inwardSamples;
                    }
                }
            }
            // Shaded overlays can contain more pixels than the actual lid.
            // Their disconnected islands must not define every lash's motion.
            upperContact = aperture.upper.duplicate();
            upperContainsLower = below.size() > 1 && high - low > eye.width * .25;
            if (upperContainsLower) lowerContact = controls_detail::contactProfile(below, eye, false);
        }
        Json topology{Object{}};
        if (upperOwner && readControlMap(materialById, upperOwner, 350).sourceObjectRef().if_contains("alpha_runs_32")) {
            topology = observation::ngRigEyelashTopology(
                readControlMap(materialById, upperOwner, 351), eye.origin, eye.tangent, context);
            if (!hasReference && read(topology, "medial_resolved").as_bool())
                raiseInnerCorner(read(topology, "inner_left").as_bool());
        }
        if (!lowerSupport.empty()) lowerContact = controls_detail::contactProfile(lowerSupport, eye, false);
        // Only the main upper rim can own these returns. Limit the closing
        // band to their painted extent and taper it into the unchanged lash.
        auto rimLimit = (upperContainsLower ? lowerContact : upperContact).duplicate();
        bool hasReturn = false;
        for (std::size_t i = 0; i < aperture.axis.size(); ++i) {
            const auto x = aperture.axis[i];
            const auto& edge = returns[x > 0];
            if (edge.inwardSamples < 3) continue;
            const double t = clamp(1. + (std::abs(x) - edge.inner) / (eye.width / 8), 0., 1.);
            if (t == 0. || edge.tip <= rimLimit[i]) continue;
            rimLimit[i] += t * t * (3. - 2. * t) * (edge.tip - rimLimit[i]);
            hasReturn = true;
        }
        Slice<double> heights;
        for (std::size_t i = 0; i < aperture.axis.size(); ++i) heights.append(aperture.lower[i] - aperture.upper[i]);
        const double height = percentile(heights, .5);
        const auto blinkName = "Eye::" + side + "::Blink";
        mechanism(blinkName, {0., .25, .5, .75, 1.}, {-1., 0., 1.}, {"sclera", "upper", "lower", "corner", "fold"}, side, eye,
            [&](std::string_view kind, Point2 p, double blink, double expression, Json material) {
                const bool joinedRims = kind == "upper" && (upperContainsLower || hasReturn) &&
                    contracts::ngRigUnsigned(read(material, "uuid")) == upperOwner;
                return controls_detail::blinkDisplacement(joinedRims ? "corner" : kind, p, blink, expression, eye, aperture,
                    flatClose, smileClose, expressionOffset, upperContact, joinedRims ? rimLimit : lowerContact);
            });
        if (!mechanisms.empty() && read(mechanisms[mechanisms.size() - 1], "name").as_string().view() == blinkName)
            mechanisms[mechanisms.size() - 1].as_object()["contact_curves"] = record({
                {"tangent", numbers(aperture.axis)}, {"frame_origin", point(eye.origin)}, {"frame_tangent", point(eye.tangent)},
                {"upper_lower_edge", numbers(upperContact)}, {"lower_upper_edge", numbers(lowerContact)},
                {"white_boundary_owner", Json(whiteOwner)}, {"upper_owner", Json(upperOwner)},
                {"upper_part_contains_lower_band", Json(upperContainsLower)}, {"neutral_target", numbers(flatClose)},
                {"open_sclera_lower_reference", numbers(downClose)}, {"smile_target", numbers(smileClose)},
                {"expression_range", Json(.3)}, {"eyelash_topology", topology}});
        mechanism("Eye::" + side + "::X-Y", {-1., -.5, 0., .5, 1.}, {-1., 0., 1.}, {"iris"}, side, eye,
            [&](std::string_view, Point2, double x, double y, Json) { return controls_detail::irisDisplacement(x, y, eye, height); });
        mechanism("Eyebrow::" + side, {-1., -.5, 0., .5, 1.}, {-1., 0., 1.}, {"brow"}, side, eye,
            [&](std::string_view, Point2 p, double x, double y, Json) { return controls_detail::eyebrowDisplacement(p, x, y, eye); });
        const auto owner = whiteOwner;
        for (const auto target : targets) if (read(target, "side").as_string().view() == side &&
                feature(readControlMap(materialById, contracts::ngRigUnsigned(read(target, "part")), 394)) == "iris")
            masks.append(record({{"part", read(target, "part")}, {"source", Json(owner)}}));
    }
    auto mouth = supports("mouth", "");
    if (!mouth.empty()) {
        std::vector<std::uint64_t> cavities,interior;
        for (const auto& target : targets) {
            const auto id=contracts::ngRigUnsigned(read(target,"part"));
            const auto material=readControlMap(materialById,id,__LINE__);
            const auto role=contracts::ngRigString(material,literal("feature"),literal(""));
            if (role.view()=="mouth") cavities.push_back(id);
            if (role.view()=="mouth_tongue" || role.view().ends_with("_teeth")) interior.push_back(id);
        }
        // Imported clipping is evidence for the aperture even when its rim
        // has the same semantic role. Never choose between unrelated mouths.
        if (cavities.size()==1) apertureId=cavities.front();
        else for (auto id : interior) {
            const auto material=readControlMap(materialById,id,__LINE__);
            const auto* receiver=material.sourceObjectRef().if_contains("receiver");
            if (!receiver) continue;
            const auto parent=contracts::ngRigUnsigned(*receiver);
            if (std::find(cavities.begin(),cavities.end(),parent)==cavities.end()) continue;
            if (apertureId && apertureId!=parent) { apertureId=0; break; }
            apertureId=parent;
        }
        if (apertureId) for (auto id : interior) {
            const auto material=readControlMap(materialById,id,__LINE__);
            const auto* receiver=material.sourceObjectRef().if_contains("receiver");
            if (!receiver || contracts::ngRigUnsigned(*receiver)==apertureId)
                masks.append(record({{"part",Json(id)},{"source",Json(apertureId)}}));
        }
        Slice<Point2> base;
        for (const auto target : targets) {
            if (apertureId && contracts::ngRigUnsigned(read(target,"part"))!=apertureId) continue;
            auto material = readControlMap(materialById, contracts::ngRigUnsigned(read(target, "part")), 401);
            if (contracts::ngRigString(material, literal("feature"), literal("")).view() == "mouth")
                base.append(contracts::ngRigPoints(read(material, "cloud")));
        }
        if (base.empty()) for (const auto target : targets) {
            auto material = readControlMap(materialById, contracts::ngRigUnsigned(read(target, "part")), 405);
            if (contracts::ngRigString(material, literal("feature"), literal("")).view() == "mouth_outline")
                base.append(contracts::ngRigPoints(read(material, "cloud")));
        }
        if (base.empty()) base = mouth;
        Frame mouthFrame;
        mouthFrame.tangent = Point2{1., 0.};
        if (eyes.size() == 2) {
            const auto r = readControlMap(eyes, "R", 411).origin, l = readControlMap(eyes, "L", 411).origin;
            mouthFrame.tangent = Point2{l[0] - r[0], l[1] - r[1]};
            const double length = std::sqrt(mouthFrame.tangent[0] * mouthFrame.tangent[0] + mouthFrame.tangent[1] * mouthFrame.tangent[1]);
            for (auto& value : mouthFrame.tangent) value /= length;
        }
        mouthFrame.normal = Point2{-mouthFrame.tangent[1], mouthFrame.tangent[0]};
        Slice<double> stations, y;
        for (const auto p : base) { const auto q = mouthFrame.local(p); stations.append(q[0]); y.append(q[1]); }
        const double low = percentile(stations, .01), high = percentile(stations, .99), middle = percentile(y, .5);
        mouthFrame.width = high - low;
        mouthFrame.origin = Point2{(low + high) / 2 * mouthFrame.tangent[0] + middle * mouthFrame.normal[0],
            (low + high) / 2 * mouthFrame.tangent[1] + middle * mouthFrame.normal[1]};
        const double height = std::max(percentile(y, 1) - percentile(y, 0), mouthFrame.width * .01);
        // Measure the edges facing the aperture. Skin backings and highlights
        // can extend far beyond the stroke on the opposite edge.
        Slice<Point2> upperInk,lowerInk;
        for (const auto& target : targets) {
            const auto id=contracts::ngRigUnsigned(read(target,"part"));
            const auto material=readControlMap(materialById,id,__LINE__);
            const auto role=contracts::ngRigString(material,literal("feature"),literal(""));
            if (role.view()!="mouth_lower_lip" && role.view()!="mouth_upper_lip") continue;
            auto points=contracts::ngRigPoints(read(material,"cloud"));
            if (const auto* strong=material.sourceObjectRef().if_contains("draw_order_cloud")) {
                const auto solid=contracts::ngRigPoints(*strong);
                const auto span=[&](const auto& cloud) {
                    double lo=INFINITY,hi=-INFINITY;
                    for (const auto p : cloud) {
                        const auto u=mouthFrame.local(p)[0];
                        lo=std::min(lo,u); hi=std::max(hi,u);
                    }
                    return hi-lo;
                };
                if (solid.size()>=32 && span(solid)>=.75*span(points)) points=solid;
            }
            (role.view()=="mouth_lower_lip" ? lowerInk : upperInk).append(points);
        }
        controls_detail::Profile upperLip,lowerLip;
        splitMouth=apertureId && !upperInk.empty() && !lowerInk.empty() && mouthFrame.width>0.;
        const auto lipEdges=[&](double at) {
            const auto top=sample(upperLip,upperLip.lower,at), bottom=sample(lowerLip,lowerLip.upper,at);
            // Use the centre of thin ink, but only the inner stroke on a
            // solid lip. The outer skin is carried by the same displacement.
            const double halfStroke=.015*mouthFrame.width;
            return std::pair{top-std::min(halfStroke,.5*(top-sample(upperLip,upperLip.upper,at))),
                bottom+std::min(halfStroke,.5*(sample(lowerLip,lowerLip.lower,at)-bottom))};
        };
        Point2 closureEnds{};
        if (splitMouth) {
            upperLip=controls_detail::profile(upperInk,mouthFrame);
            lowerLip=controls_detail::profile(lowerInk,mouthFrame);
            for (std::size_t side=0;side<2;++side) {
                const double x=(static_cast<double>(side)-.5)*mouthFrame.width;
                const auto [top,bottom]=lipEdges(x);
                closureEnds[side]=std::midpoint(top,bottom);
            }
        }
        mechanism("Mouth::Open", {-1., -.5, 0., .5, 1.}, {-1., 0., 1.}, {"mouth"}, "", mouthFrame,
            [&](std::string_view, Point2 p, double x, double expression, Json material) {
                const auto role=contracts::ngRigString(material,literal("feature"),literal(""));
                const auto id=contracts::ngRigUnsigned(read(material,"uuid"));
                const bool rigid=role.view()=="mouth_tongue" || role.view().ends_with("_teeth");
                const double u=std::clamp(2.*p[0]/mouthFrame.width,-1.,1.);
                const double bend=expression*mouthFrame.width*controls_detail::mouthExpressionTravel*(1.-u*u);
                if (splitMouth && x<0.) {
                    const auto [top,bottom]=lipEdges(p[0]);
                    const double contact=std::midpoint(top,bottom);
                    if (id==apertureId) {
                        // The clipping aperture vanishes onto its corner chord.
                        // A curved zero-area mesh flips triangles during interpolation.
                        // The visible lips carry the measured curved contact line.
                        const double t=p[0]/mouthFrame.width+.5;
                        const double closed=std::lerp(closureEnds[0],closureEnds[1],t);
                        return Point2{0.,-x*(closed-p[1])+(1.+x)*bend};
                    }
                    if (role.view()=="mouth_lower_lip") return Point2{0.,-x*(contact-bottom)+bend};
                    if (role.view()=="mouth_upper_lip") return Point2{0.,-x*(contact-top)+bend};
                }
                if (splitMouth && x>0. && (role.view()=="mouth_upper_lip" || role.view()=="mouth_lower_lip")) {
                    // Translate the two strokes apart. Scaling about the
                    // aperture centre barely opens a lip pair painted shut.
                    const double travel=controls_detail::mouthOpeningTravel*x*mouthFrame.width*(1.-u*u);
                    return Point2{0.,bend+(role.view()=="mouth_upper_lip" ? -travel : travel)};
                }
                if (rigid && apertureId) {
                    // Tooth and tongue paint retain their thickness. Only
                    // the aperture clips them when the lips come together.
                    const double travel=controls_detail::mouthOpeningTravel*std::max(x,0.)*mouthFrame.width;
                    return Point2{0.,role.view()=="mouth_upper_teeth" ? -travel : travel};
                }
                return controls_detail::mouthDisplacement(p,x,expression,mouthFrame,height);
            });
        if (!mechanisms.empty() && read(mechanisms[mechanisms.size() - 1], "name").as_string().view() == "Mouth::Open")
            mechanisms[mechanisms.size() - 1].as_object()["source_frame"] = record({
                {"origin", point(mouthFrame.origin)}, {"tangent", point(mouthFrame.tangent)}, {"width", Json(mouthFrame.width)}});
    }
    Array drawOrder, overlappingBackings;
    IdMap<double> desiredZ;
    for (const auto target : targets) desiredZ[contracts::ngRigUnsigned(read(target, "part"))] =
        contracts::ngRigNumber(contracts::ngRigGet(target, literal("absolute_zsort"), Json(0.)));
    for (const auto target : targets) {
        const auto faceId = contracts::ngRigUnsigned(read(target, "part"));
        auto face = readControlMap(materialById, faceId, 447);
        if (contracts::ngRigString(face, literal("role"), literal("")).view() != "face") continue;
        auto compositeScope = contracts::ngRigGet(target, literal("composite_scope"), Json(Array{}));
        Slice<std::uint64_t> supported;
        double highest = -std::numeric_limits<double>::infinity();
        for (const auto candidate : targets) {
            auto material = readControlMap(materialById, contracts::ngRigUnsigned(read(candidate, "part")), 453);
            if (feature(material).empty()) continue;
            const auto partId=contracts::ngRigUnsigned(read(candidate,"part"));
            double sort=readControlMap(desiredZ,partId,458);
            const auto scope=contracts::ngRigGet(candidate,literal("composite_scope"),Json(Array{}));
            if (scope!=compositeScope) {
                // A nested mechanism is drawn as one unit in the skin's scope.
                // Its internal mask/paint order is private to that composite.
                const auto outer=compositeScope.sourceArrayValue();
                const auto inner=scope.sourceArrayValue();
                const auto* sorts=candidate.sourceObjectRef().if_contains("composite_zsort");
                if (!sorts || inner.size()<=outer.size() ||
                    !std::equal(outer.begin(),outer.end(),inner.begin())) continue;
                const auto order=sorts->sourceArrayValue();
                if (order.size()!=inner.size()) continue;
                sort=contracts::ngRigNumber(order[outer.size()]);
            }
            const auto* strong = material.sourceObjectRef().if_contains("draw_order_cloud");
            if (strong == nullptr) continue;
            if (observation::ngRigAlphaCoverage(face, contracts::ngRigPoints(*strong), literal("alpha_runs_128"), nullptr) > .5) {
                supported.append(partId);
                highest=std::max(highest,sort);
            }
        }
        if (supported.empty()) continue;
        const double next = std::max(readControlMap(desiredZ, faceId, 462), highest + .25);
        const auto change = [&](Json node, double value, const char* reason) {
            const auto id = contracts::ngRigUnsigned(read(node, "part"));
            const double original = contracts::ngRigNumber(contracts::ngRigGet(node, literal("absolute_zsort"), Json(0.)));
            const double relative = contracts::ngRigNumber(contracts::ngRigGet(node, literal("relative_zsort"), Json(0.)));
            drawOrder.append(record({{"part", read(node, "part")}, {"absolute_zsort", Json(value)},
                {"relative_zsort", Json(value - original + relative)}, {"reason", Json(reason)}}));
            desiredZ[id] = value;
        };
        if (next != readControlMap(desiredZ, faceId, 471)) change(target, next, "skin behind independent facial mechanisms");
        const auto* faceCloud = face.sourceObjectRef().if_contains("draw_order_cloud");
        if (faceCloud == nullptr) continue;
        for (const auto candidate : targets) {
            auto ear = readControlMap(materialById, contracts::ngRigUnsigned(read(candidate, "part")), 475);
            if (contracts::ngRigString(ear, literal("role"), literal("")).view() != "ear" ||
                    contracts::ngRigGet(candidate, literal("composite_scope"), Json(Array{})) != compositeScope) continue;
            const double coverage = observation::ngRigAlphaCoverage(ear, contracts::ngRigPoints(*faceCloud),
                literal("alpha_runs_128"), nullptr);
            if (coverage <= .5) continue;
            overlappingBackings.append(record({{"ear", read(candidate, "part")}, {"face", read(target, "part")},
                {"face_alpha_coverage", Json(coverage)}}));
            const double value = std::max(readControlMap(desiredZ, contracts::ngRigUnsigned(read(candidate, "part")), 482),
                readControlMap(desiredZ, faceId, 482) + .25);
            if (value != readControlMap(desiredZ, contracts::ngRigUnsigned(read(candidate, "part")), 483))
                change(candidate, value, "ear artwork covering skin stays behind the separate skin");
        }
    }
    return record({{"schema_version", Json("rig-controls-d/1")}, {"mechanisms", Json(mechanisms)},
        {"draw_order", Json(drawOrder)}, {"overlapping_ear_backings", Json(overlappingBackings)},
        {"masks", Json(masks)}, {"source_sha256", read(state, "source_sha256")}});
}

} // namespace nijigenerate::autorig::deterministic::controls
