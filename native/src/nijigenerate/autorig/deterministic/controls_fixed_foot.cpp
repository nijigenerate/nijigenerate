#include "controls_fixed_foot.hpp"
#include "controls.hpp"
#include "controls_dependencies.hpp"
#include "templates.hpp"
#include "geometry.hpp"
#include <nijigenerate/compat/throwable.hpp>
#include <common/resource_key_map.hpp>
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <boost/multiprecision/cpp_bin_float.hpp>
#endif
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <numbers>

namespace nijigenerate::autorig::deterministic::controls_detail {
namespace {
struct IdHash {
    std::size_t operator()(std::uint64_t value) const noexcept {
        constexpr auto shift = sizeof(std::size_t) < sizeof(value) ? sizeof(std::size_t) * 8 : 0;
        return static_cast<std::size_t>(value ^ (shift ? value >> shift : 0));
    }
};
using FixedFootSeen = nicxlive::core::common::ResourceKeyMap<std::uint64_t, bool,
    IdHash, std::equal_to<std::uint64_t>>;

template<std::size_t N>
void enforce(bool condition, const char (&message)[N], std::size_t line) {
    if (!condition) throw compat::ThrowableException(contracts::detail::copyContractMessage(std::string_view(message,N-1)),
        compat::RetainedString::fromStaticLiteral("source/nijigenerate/autorig/deterministic/controls.d"), line);
}

double fixedFootAngle(double magnitude, double key) {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    using SourceReal = boost::multiprecision::cpp_bin_float_double_extended;
    const SourceReal pi = boost::multiprecision::ldexp(SourceReal(std::uint64_t{0xc90fdaa22168c235}), -62);
    const SourceReal product = SourceReal(magnitude * key) * pi;
    const SourceReal angle = product / SourceReal(180);
    return angle.convert_to<double>();
#else
    return magnitude * key * std::numbers::pi_v<long double> / 180;
#endif
}
}

FixedFootTargetInput prepareFixedFootTarget(core::settings::SettingsJsonValue target,
    core::settings::SettingsJsonValue landmarks) {
    FixedFootTargetInput prepared;
    prepared.side = target.sourceIndexValue("side").as_string();
    const auto side = std::string(prepared.side.view());
    prepared.joints = {contracts::ngRigPoint(landmarks.sourceIndexValue("hip." + side)),
        contracts::ngRigPoint(landmarks.sourceIndexValue("knee." + side)),
        contracts::ngRigPoint(landmarks.sourceIndexValue("ankle." + side))};
    prepared.axis = contracts::Point2{prepared.joints[2][0] - prepared.joints[0][0],
        prepared.joints[2][1] - prepared.joints[0][1]};
    const double length = std::sqrt(prepared.axis[0] * prepared.axis[0] +
        prepared.axis[1] * prepared.axis[1]);
    enforce(length > 0, "Degenerate fixed-foot axis", 520);
    for (auto& value : prepared.axis) value /= length;
    for (std::size_t i = 0; i < prepared.joints.size(); ++i) {
        const auto point = prepared.joints[i];
        prepared.stations[i] = (point[0] - prepared.joints[0][0]) * prepared.axis[0] +
            (point[1] - prepared.joints[0][1]) * prepared.axis[1];
    }
    enforce(prepared.stations[0] < prepared.stations[1] && prepared.stations[1] < prepared.stations[2],
        "Nonmonotone fixed-foot stations", 523);
    prepared.xs = contracts::ngRigNumbers(target.sourceIndexValue("xs"));
    prepared.ys = contracts::ngRigNumbers(target.sourceIndexValue("ys"));
    prepared.matrix = contracts::ngRigNumbers(target.sourceIndexValue("parent_to_root"));
    const double m00 = prepared.matrix[0];
    const double m11 = prepared.matrix[4];
    const double m01 = prepared.matrix[1];
    const double m10 = prepared.matrix[3];
    prepared.determinant = m00 * m11 - m01 * m10;
    enforce(std::abs(prepared.determinant) > 1e-12, "Singular fixed-foot carrier frame", 527);
    return prepared;
}

core::settings::SettingsJsonValue fixedFootKey(core::settings::SettingsJsonValue target,
    std::size_t index, double angle, std::array<contracts::Point2, 3> joints,
    contracts::Point2 pelvis, contracts::Point2 axis, contracts::Point3 stations,
    compat::Slice<double> xs, compat::Slice<double> ys, compat::Slice<double> matrix,
    double determinant, compat::RetainedStringSlice side,
    const std::array<contracts::Point2, 3>* nativeDisplacement) {
    using core::settings::SettingsJsonArray;
    using core::settings::SettingsJsonObject;
    using core::settings::SettingsJsonValue;
    std::array<contracts::Point2, 3> delta;
    for (std::size_t i = 0; i < joints.size(); ++i) {
        const auto point = joints[i];
        const double x = point[0] - pelvis[0], y = point[1] - pelvis[1];
        delta[i] = contracts::Point2{
            std::cos(angle) * x - std::sin(angle) * y + pelvis[0] - point[0],
            std::sin(angle) * x + std::cos(angle) * y + pelvis[1] - point[1]};
    }
    if(nativeDisplacement)delta=*nativeDisplacement;
    delta[2] = contracts::Point2{0., 0.};
    compat::Slice<contracts::Point2> posed, rest;
    compat::Slice<double> offsets;
    for (const double y : ys) for (const double x : xs) {
        rest.append(contracts::Point2{x, y});
        const contracts::Point2 world{matrix[0] * x + matrix[1] * y + matrix[2],
            matrix[3] * x + matrix[4] * y + matrix[5]};
        const double station = (world[0] - joints[0][0]) * axis[0] +
            (world[1] - joints[0][1]) * axis[1];
        const std::size_t segment = station <= stations[1] ? 0 : 1;
        const double weight = smoothStep((station - stations[segment]) /
            (stations[segment + 1] - stations[segment]));
        contracts::Point2 displacement{
            delta[segment][0] * (1 - weight) + delta[segment + 1][0] * weight,
            delta[segment][1] * (1 - weight) + delta[segment + 1][1] * weight};
        if (target.sourceIndexValue("bones").as_array().size() == 1 &&
                target.sourceIndexValue("bones").sourceIndexValue(std::size_t{0}).as_string().view() ==
                    std::string("Foot.") + std::string(side.view()))
            displacement = contracts::Point2{0., 0.};
        contracts::Point2 local{(matrix[4] * displacement[0] - matrix[1] * displacement[1]) / determinant,
            (-matrix[3] * displacement[0] + matrix[0] * displacement[1]) / determinant};
        for (auto& value : local) value = std::round(value * 1e4) / 1e4;
        offsets.append(local[0]);
        offsets.append(local[1]);
        posed.append(contracts::Point2{x + local[0], y + local[1]});
    }
    auto validation = geometry::ngRigValidateGrid(posed, xs.size(), .05, rest, geometry::GridOrientation::Report);
    SettingsJsonObject operation;
    operation["grid"] = target.sourceIndexValue("grid");
    operation["parameter"] = "Body::Roll";
    operation["key"] = SettingsJsonValue(SettingsJsonArray{
        SettingsJsonValue(index), SettingsJsonValue(std::size_t{0})});
    SettingsJsonArray values;
    for (const double offset : offsets) values.append(SettingsJsonValue(offset));
    operation["values"] = SettingsJsonValue(values);
    operation["validation"] = validation;
    return SettingsJsonValue(operation);
}

namespace {
contracts::Point2 rollDisplacement(contracts::Point2 p,compat::Slice<double> xs,compat::Slice<double> ys,
        compat::Slice<double> matrix,compat::Slice<double> offsets) {
    const auto& m=matrix;
    const auto det=m[0]*m[4]-m[1]*m[3];
    enforce(std::abs(det)>1e-12,"Singular fixed-foot carrier frame",__LINE__);
    const double dx=p[0]-m[2],dy=p[1]-m[5];
    const double lx=(m[4]*dx-m[1]*dy)/det,ly=(-m[3]*dx+m[0]*dy)/det;
    std::size_t ix=0,iy=0;
    while (ix+2<xs.size() && lx>xs[ix+1]) ++ix;
    while (iy+2<ys.size() && ly>ys[iy+1]) ++iy;
    const double u=std::clamp((lx-xs[ix])/(xs[ix+1]-xs[ix]),0.,1.);
    const double v=std::clamp((ly-ys[iy])/(ys[iy+1]-ys[iy]),0.,1.);
    contracts::Point2 local{};
    for (std::size_t axis=0;axis<2;++axis) {
        const auto a=(iy*xs.size()+ix)*2+axis;
        const auto b=a+xs.size()*2;
        local[axis]=(1-v)*((1-u)*offsets[a]+u*offsets[a+2])+v*((1-u)*offsets[b]+u*offsets[b+2]);
    }
    return {m[0]*local[0]+m[1]*local[1],m[3]*local[0]+m[4]*local[1]};
}

// A boot shaft or a highlight can end well above the actual sole. Use
// the lower envelope of all foot artwork on this grid, per anatomical side.
compat::Slice<contracts::Point2> soleSupport(const core::settings::SettingsJsonArray& targets,
        std::uint64_t grid,const core::settings::SettingsJsonValue& landmarks) {
    compat::Slice<contracts::Point2> contacts;
    for (const auto left:{true,false}) {
        compat::Slice<contracts::Point2> points;
        for (const auto& target:targets) {
            const auto* role=target.sourceObjectRef().if_contains("role");
            if (!role || role->as_string().view()!="foot" ||
                    contracts::ngRigUnsigned(target.sourceIndexValue("grid"))!=grid) continue;
            const auto side=target.sourceIndexValue("side").as_string();
            if (side.view()!="Both" && side.view()!=(left?"L":"R")) continue;
            const auto* world=target.sourceObjectRef().if_contains("world");
            if (!world) continue;
            const auto cloud=contracts::ngRigPoints(*world);
            if (side.view()!="Both") {
                points.append(cloud);
                continue;
            }
            const auto l=contracts::ngRigPoint(landmarks.sourceIndexValue("ankle.L"));
            const auto r=contracts::ngRigPoint(landmarks.sourceIndexValue("ankle.R"));
            for (const auto p:cloud) {
                const auto lateral=(p[0]-(l[0]+r[0])*.5)*(l[0]-r[0])+(p[1]-(l[1]+r[1])*.5)*(l[1]-r[1]);
                if ((lateral>0.)==left) points.append(p);
            }
        }
        if (points.empty()) continue;
        const auto ankle=contracts::ngRigPoint(landmarks.sourceIndexValue(left?"ankle.L":"ankle.R"));
        double bottom=ankle[1];
        for (auto p:points) bottom=std::max(bottom,p[1]);
        if (bottom<=ankle[1]) continue;
        const auto band=.05*(bottom-ankle[1]);
        for (auto p:points) if (p[1]>=bottom-band) contacts.append(p);
    }
    return contacts;
}

// Blend the two limb fields once on a shared lattice. At each ankle
// the opposite chain has zero weight, with a smooth transition at the hip.
core::settings::SettingsJsonValue sharedFootKey(core::settings::SettingsJsonValue left,
        core::settings::SettingsJsonValue right, const FixedFootTargetInput& l, const FixedFootTargetInput& r) {
    const auto a=contracts::ngRigNumbers(left.sourceIndexValue("values"));
    const auto b=contracts::ngRigNumbers(right.sourceIndexValue("values"));
    const auto distance=[](contracts::Point2 p,const FixedFootTargetInput& leg) {
        double best=std::numeric_limits<double>::infinity();
        for (std::size_t i=0;i<2;++i) {
            const auto u=leg.joints[i], v=leg.joints[i+1];
            const double dx=v[0]-u[0],dy=v[1]-u[1];
            const auto t=std::clamp(((p[0]-u[0])*dx+(p[1]-u[1])*dy)/(dx*dx+dy*dy),0.,1.);
            const double x=p[0]-u[0]-t*dx,y=p[1]-u[1]-t*dy;
            best=std::min(best,x*x+y*y);
        }
        return best;
    };
    const auto& m=l.matrix;
    compat::Slice<contracts::Point2> posed,rest;
    core::settings::SettingsJsonArray values;
    for (auto y:l.ys) for (auto x:l.xs) {
        const contracts::Point2 p{m[0]*x+m[1]*y+m[2],m[3]*x+m[4]*y+m[5]};
        const double dl=distance(p,l),dr=distance(p,r);
        const auto w=dl+dr>0. ? dr/(dl+dr) : .5;
        const auto i=2*rest.size();
        const double dx=w*a[i]+(1.-w)*b[i],dy=w*a[i+1]+(1.-w)*b[i+1];
        values.append(dx);
        values.append(dy);
        rest.append(contracts::Point2{x,y});
        posed.append(contracts::Point2{x+dx,y+dy});
    }
    const auto validation=geometry::ngRigValidateGrid(posed,l.xs.size(),.05,rest);
    left.as_object()["values"]=core::settings::SettingsJsonValue(values);
    left.as_object()["validation"]=validation;
    return left;
}
}
} // namespace nijigenerate::autorig::deterministic::controls_detail

namespace nijigenerate::autorig::deterministic::controls {

core::settings::SettingsJsonValue ngRigCompileFixedFootCorrections(core::settings::SettingsJsonValue state,
    core::settings::SettingsJsonValue program, std::shared_ptr<framework::AutoRigTaskContext> context) {
    using core::settings::SettingsJsonArray;
    using core::settings::SettingsJsonObject;
    using core::settings::SettingsJsonValue;
    SettingsJsonArray operations, unavailable;
    const auto recordUnavailable = [&](std::uint32_t part, framework::AutoRigTaskState status,
        const framework::Text& message) {
        SettingsJsonObject info;
        info["part"] = part;
        info["reason"] = core::settings::SettingsString(message);
        unavailable.append(SettingsJsonValue(info));
        if (context) context->recordUnit({{part}, status, message});
    };
    if (contracts::ngRigString(state, compat::RetainedString::fromStaticLiteral("kind"),
            compat::RetainedString::fromStaticLiteral("humanoid")).view() != "humanoid") {
        SettingsJsonObject report;
        report["operations"] = SettingsJsonValue(operations);
        return SettingsJsonValue(report);
    }
    auto landmarks = program.sourceIndexValue("scaffold").sourceIndexValue("landmarks");
    const auto pelvis = contracts::ngRigPoint(landmarks.sourceIndexValue("pelvis"));
    const double magnitude = contracts::ngRigNumber(
        templates::ngRigHumanoidPrior().sourceIndexValue("drivers").sourceIndexValue("body_roll_degrees"));
    controls_detail::FixedFootSeen seen;
    const auto targets = state.sourceIndexValue("targets").as_array();
    for (const auto target : targets) {
        if (!target.sourceIndexValue("owner").as_string().view().starts_with("leg:") ||
                seen.contains(contracts::ngRigUnsigned(target.sourceIndexValue("grid")))) continue;
        const auto grid = contracts::ngRigUnsigned(target.sourceIndexValue("grid"));
        const auto part = static_cast<std::uint32_t>(contracts::ngRigUnsigned(target.sourceIndexValue("part")));
        if (context && !context->acceptsTarget(part)) continue;
        seen[grid] = true;
        bool left=false,right=false,unknown=false;
        for (const auto& other:targets) {
            if (!other.sourceIndexValue("owner").as_string().view().starts_with("leg:") ||
                    contracts::ngRigUnsigned(other.sourceIndexValue("grid"))!=grid) continue;
            const auto side=other.sourceIndexValue("side").as_string();
            left |= side.view()=="L" || side.view()=="Both";
            right |= side.view()=="R" || side.view()=="Both";
            unknown |= side.view()!="L" && side.view()!="R" && side.view()!="Both";
        }
        if (unknown || (!left && !right)) {
            recordUnavailable(part,framework::AutoRigTaskState::Blocked,"Missing anatomical leg support");
            continue;
        }
        SettingsJsonArray unitOperations;
        try {
            std::array<SettingsJsonValue,5> nativeKeys{};
            const bool registered=program.sourceObjectRef().if_contains("reference_template")!=nullptr;
            if(registered) {
                const auto allKeys=state.sourceIndexValue("native_leg_roll_keys").sourceArrayValue();
                for (auto key:allKeys) {
                    if (contracts::ngRigUnsigned(key.sourceIndexValue("grid"))!=grid) continue;
                    const auto kp=contracts::ngRigNumbers(key.sourceIndexValue("key"));
                    controls_detail::enforce(kp.size()==2 && kp[0]>=0 && kp[0]<5 &&
                        kp[0]==std::floor(kp[0]) && kp[1]==0,"Invalid native leg roll key",__LINE__);
                    auto& slot=nativeKeys[static_cast<std::size_t>(kp[0])];
                    controls_detail::enforce(slot.is_null(),"Duplicate native leg roll key",__LINE__);
                    slot=key;
                }
                const auto xs=contracts::ngRigNumbers(target.sourceIndexValue("xs"));
                const auto ys=contracts::ngRigNumbers(target.sourceIndexValue("ys"));
                const auto contacts=controls_detail::soleSupport(targets,grid,landmarks);
                const auto matrix=contracts::ngRigNumbers(target.sourceIndexValue("parent_to_root"));
                constexpr double maxSoleMotion=.5; // Half a source pixel in the root frame.
                bool folded=false,slipping=false;
                compat::Slice<contracts::Point2> rest;
                for(auto y:ys)for(auto x:xs)rest.append(contracts::Point2{x,y});
                for(const auto& key:nativeKeys) {
                    controls_detail::enforce(!key.is_null(),"Missing native leg roll key",__LINE__);
                    const auto offsets=contracts::ngRigNumbers(key.sourceIndexValue("offsets"));
                    controls_detail::enforce(offsets.size()==rest.size()*2,"Native leg roll size mismatch",531);
                    auto posed=rest.duplicate();for(std::size_t i=0;i<rest.size();++i)
                        for(std::size_t axis=0;axis<2;++axis)posed[i][axis]+=offsets[i*2+axis];
                    const auto validation = geometry::ngRigValidateGrid(posed,xs.size(),.02,rest,
                        geometry::GridOrientation::Report);
                    folded |= !validation.sourceIndexValue("local_orientation_preserved").as_bool();
                    for (const auto p:contacts) {
                        const auto move=controls_detail::rollDisplacement(p,xs,ys,matrix,offsets);
                        if (std::hypot(move[0],move[1])>maxSoleMotion) {
                            slipping=true;
                            break;
                        }
                    }
                }
                if (!folded && !slipping) continue;
            }
            const bool shared=left && right;
            const auto prepare=[&](const char* value) {
                auto limb=SettingsJsonValue(target.sourceObjectRef().duplicate());
                limb.as_object()["side"]=core::settings::SettingsString(compat::RetainedString(value));
                return controls_detail::prepareFixedFootTarget(limb,landmarks);
            };
            const auto first=prepare(left?"L":"R");
            const auto second=shared ? prepare("R") : first;
            const double keys[5]{-1., -.5, 0., .5, 1.};
            for (std::size_t index = 0; index < 5; ++index) {
                contracts::ngRigCheckpoint(context);
                const double angle = controls_detail::fixedFootAngle(magnitude, keys[index]);
                const auto solve=[&](const controls_detail::FixedFootTargetInput& prepared) {
                    std::array<contracts::Point2,3> displacement{};
                    if(registered) {
                        const auto offsets=contracts::ngRigNumbers(nativeKeys[index].sourceIndexValue("offsets"));
                        for (std::size_t joint=0;joint<2;++joint)
                            displacement[joint]=controls_detail::rollDisplacement(prepared.joints[joint],
                                prepared.xs,prepared.ys,prepared.matrix,offsets);
                    }
                    return controls_detail::fixedFootKey(target, index, angle, prepared.joints,
                        pelvis, prepared.axis, prepared.stations, prepared.xs, prepared.ys, prepared.matrix,
                        prepared.determinant, prepared.side,registered?&displacement:nullptr);
                };
                auto operation=solve(first);
                if (shared) operation=controls_detail::sharedFootKey(operation,solve(second),first,second);
                unitOperations.append(operation);
            }
        } catch (const compat::ThrowableException& error) {
            contracts::ngRigCheckpoint(context);
            if (!context) throw;
            recordUnavailable(part, framework::AutoRigTaskState::Failed, error.msg);
            continue;
        }
        for (const auto& operation : unitOperations) operations.append(operation);
        if (context && !unitOperations.empty())
            context->recordUnit({{part}, framework::AutoRigTaskState::Succeeded, {}});
    }
    SettingsJsonObject report;
    report["operations"] = SettingsJsonValue(operations);
    if (!unavailable.empty()) report["unavailable"] = SettingsJsonValue(unavailable);
    report["method"] = "shared longitudinal cubic Hermite with fixed ankle";
    report["program_sha256"] = program.sourceIndexValue("content_sha256");
    auto result = SettingsJsonValue(report);
    result.as_object()["content_sha256"] = core::settings::SettingsString(contracts::ngRigDigest(result));
    return result;
}

} // namespace nijigenerate::autorig::deterministic::controls
