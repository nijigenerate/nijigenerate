#include <nijigenerate/autorig/deterministic/controls.hpp>
#include <nijigenerate/autorig/json.hpp>
#include <nijigenerate/compat/throwable.hpp>
#include <cmath>
#include <iostream>
#include <stdexcept>

namespace a = nijigenerate::autorig;
namespace rig = a::deterministic;
using Json = nijigenerate::core::settings::SettingsJsonValue;

static Json parse(const char* data) {
    return a::json::ngParseAutoRigJson(a::framework::Text(data));
}

static Json nativeState(bool folded) {
    auto state=parse(R"({"targets":[
        {"part":1,"grid":3,"owner":"leg:both","side":"Both","bones":["L","R"],
         "xs":[-1,0,1],"ys":[0,1,2],"parent_to_root":[1,0,0,0,1,0]},
        {"part":2,"grid":3,"owner":"leg:both","side":"Both","bones":["L","R"],
         "xs":[-1,0,1],"ys":[0,1,2],"parent_to_root":[1,0,0,0,1,0]}]})");
    nijigenerate::core::settings::SettingsJsonArray keys;
    for (int k=4;k>=0;--k) {
        auto key=parse(R"({"grid":3,"key":[0,0],"offsets":[0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0]})");
        key.sourceIndexAssignSlot("key").as_array()[0]=k;
        if (folded && k==0) key.sourceIndexAssignSlot("offsets").as_array()[8]=3.;
        keys.append(key);
    }
    state.sourceIndexAssignSlot("native_leg_roll_keys")=keys;
    return state;
}

int main() {
    try {
        auto program=parse(R"({"content_sha256":"test","reference_template":{},
            "scaffold":{"landmarks":{"pelvis":[0,0],"hip.L":[1,0],"hip.R":[-1,0],
                "knee.L":[1,1],"knee.R":[-1,1],"ankle.L":[1,2],"ankle.R":[-1,2]}}})");
        const auto plan=[&](Json state) {
            return rig::controls::ngRigCompileFixedFootCorrections(state,program);
        };
        const auto clean=plan(nativeState(false));
        if (!clean.sourceIndexValue("operations").sourceArrayValue().empty() ||
                clean.sourceObjectRef().if_contains("unavailable"))
            throw std::runtime_error("A valid shared grid must keep all native keys");
        auto malformed=nativeState(false);
        auto& keys=malformed.sourceIndexAssignSlot("native_leg_roll_keys").as_array();
        keys[1]=keys[0];
        bool rejected=false;
        try { plan(malformed); } catch (const nijigenerate::compat::ThrowableException&) { rejected=true; }
        if (!rejected) throw std::runtime_error("Duplicate keys passed validation");
        auto sliding=nativeState(false);
        auto& foot=sliding.sourceIndexAssignSlot("targets").as_array()[1];
        foot.sourceIndexAssignSlot("role")="foot";
        foot.sourceIndexAssignSlot("world")=parse("[[-1,3],[1,3]]");
        // Pure translation preserves every Jacobian but moves both soles.
        auto& moved=sliding.sourceIndexAssignSlot("native_leg_roll_keys").as_array()[0];
        auto& offsets=moved.sourceIndexAssignSlot("offsets").as_array();
        for (std::size_t i=0;i<offsets.size();i+=2) offsets[i]=.6;
        if (plan(sliding).sourceIndexValue("operations").sourceArrayValue().size()!=5)
            throw std::runtime_error("Orientation-preserving sole motion was missed");
        const auto repaired=plan(nativeState(true)).sourceIndexValue("operations").sourceArrayValue();
        if (repaired.size()!=5) throw std::runtime_error("The shared grid must be solved once");
        for (auto key:repaired) {
            const auto values=rig::contracts::ngRigNumbers(key.sourceIndexValue("values"));
            if (values.size()!=18) throw std::runtime_error("Incorrect shared grid size");
            for (const auto i:{12,13,16,17})
                if (std::abs(values[i])>1e-6) throw std::runtime_error("Ankle moved");
        }
        std::cout<<"Shared leg grid passed\n";
    } catch (const nijigenerate::compat::Throwable& e) {
        std::cerr<<e.msg.view()<<'\n';
        return 1;
    } catch (const std::exception& e) {
        std::cerr<<e.what()<<'\n';
        return 1;
    }
}
