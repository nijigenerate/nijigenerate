#include <nijigenerate/autorig/deterministic/evidence.hpp>
#include <nijigenerate/autorig/deterministic/program.hpp>
#include <nijigenerate/autorig/deterministic/observation.hpp>
#include <nijigenerate/autorig/deterministic/storage.hpp>
#include <nijigenerate/autorig/deterministic/contracts_json.hpp>
#include <nijigenerate/autorig/json.hpp>
#include <nijigenerate/core/settings_json_string.hpp>
#include <nijigenerate/compat/throwable.hpp>
#include <iostream>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <cmath>
#include <bit>
#include <iomanip>

static void testShoulderContact() {
    namespace a = nijigenerate::autorig;
    const auto program=a::json::ngParseAutoRigJson(a::framework::Text(R"({
        "kind":"humanoid","carriers":[{"part":2,"side":"L"}]})"));
    const auto test=[&](const char* paint, const char* cloud, bool expected) {
        const auto state=a::json::ngParseAutoRigJson(a::framework::Text(std::string(R"({
            "evidence":{"source_to_model":[[1,0,0],[0,1,0]],"landmarks":{
                "neck_base":{"xy":[-40,-30]},"chest":{"xy":[-40,0]},
                "shoulder.L":{"xy":[0,0]},"elbow.L":{"xy":[0,100]}}},
            "materials":[
                {"uuid":1,"static":false,"role":"torso","bounds":[-60,-40,39,39],
                 "texture_size":[100,80],"alpha_runs_32":)") + paint + R"(,
                 "source_root_mapping":{"vertices":[[-60,-40],[40,-40],[-60,40],[40,40]],
                 "uv":[[0,0],[1,0],[0,1],[1,1]],"triangles":[[0,1,2],[1,3,2]]}},
                {"uuid":2,"static":false,"role":"arm","bounds":[-15,-15,14,104],
                 "texture_size":[30,120],"alpha_runs_32":[0,3600],"cloud":)" + cloud + R"(,
                 "source_root_mapping":{"vertices":[[-15,-15],[15,-15],[-15,105],[15,105]],
                 "uv":[[0,0],[1,0],[0,1],[1,1]],"triangles":[[0,1,2],[1,3,2]]}}]})"));
        const auto pairs=a::deterministic::observation::ngRigPrepareShoulders(state,program).sourceArrayValue();
        if (pairs.size()!=1 || pairs[0].sourceIndexValue("matching").as_bool()!=expected)
            throw std::runtime_error("Incorrect painted shoulder contact");
        if (!expected) return;
        if (pairs[0].sourceIndexValue("matched_fraction").as_double()!=0.)
            throw std::runtime_error("The sleeve cap must lie inside the torso");
        const auto contact=a::deterministic::contracts::ngRigPoints(pairs[0].sourceIndexValue("rim_points"));
        if (contact.empty()) throw std::runtime_error("Missing shoulder seam");
        for (auto p : contact) if (p[1]>12.001 || std::abs(p[0])>15.001)
            throw std::runtime_error("Shoulder contact extends past the painted cap");
    };
    test("[0,8000]","[[0,-10],[0,10],[0,65]]",true);
    test("[0,500,7500,500]","[[0,-10],[0,10],[0,65]]",false);
    test("[0,8000]","[[0,-10],[0,10]]",false);
}

int main(int argc, char** argv) {
    namespace a = nijigenerate::autorig;
    try {
        if (argc == 1) {
            testShoulderContact();
            for (const auto& [name, expected] : std::initializer_list<std::pair<const char*, const char*>>{
                    {"Breast::Left", "bodice"}, {"Bust Right", "bodice"}, {"胸", "bodice"},
                    {"Back Head", "hair_back"}, {"後頭部", "hair_back"},
                    {"FrontHair", "hair_front"}, {"BackHair", "hair_back"}, {"SideHair::L", "hair_side"},
                    {"前髪C", "hair_front"}, {"前髪L1", "hair_front"},
                    {"首・胴体", "torso"}, {"上着", "bodice"},
                    {"上半身 影2", "torso"}, {"肩紐R-前面2", "bodice"}, {"腕R", "arm"},
                    {"パーカー袖背面R", "sleeve"}, {"脚R-輪郭", "leg"}, {"ネック-チョーカー", "torso"},
                    {"Nose Shadow", "face_feature"}, {"Neck Shadow", "neck"},
                    {"Eyebrows::Right", "face_feature"}, {"眉毛L", "face_feature"},
                    {"まぶた下 R", "face_feature"}, {"まぶた上 L", "face_feature"},
                    {"Goggle Band", "headwear"}, {"Goggles", "headwear"},
                    {"Boots::Right", "foot"}, {"足::L", "foot"},
                    {"胴体", "torso"}, {"Face Base", "face"}, {"顔面", "face"},
                    {"顔面 輪郭", "face_feature"}, {"Face::Outline", "face_feature"},
                    {"腕上::R", "arm"}, {"脚下::L", "leg"}, {"One-piece dress", "bodice"}}) {
                const auto roles = a::deterministic::evidence::ngRigMaterialRoleCandidates(a::framework::Text(name));
                if (roles.size() != 1 || roles[0].view() != expected)
                    throw std::runtime_error(std::string("Anatomical candidate missing: ") + name);
            }
            for (const auto& [name,expected] : std::initializer_list<std::pair<const char*,const char*>>{
                    {"まぶた上 L","upper"}, {"まぶた下 R","lower"}, {"眉毛L","brow"},
                    {"Eyebrows:: Right","brow"}, {"口-輪郭","mouth_outline"}}) {
                if (a::deterministic::evidence::ngRigMaterialFeature(a::framework::Text(name)).view()!=expected)
                    throw std::runtime_error(std::string("Incorrect facial feature: ")+name);
            }
            // The hem touches an arm more closely than the panel. Unrelated
            // labels, explicit cuffs and remote layers must not inherit it.
            const auto panel=a::json::ngParseAutoRigJson(a::framework::Text(R"({
                "groups":[], "materials":[
                    {"uuid":1,"name":"Jacket::Right","path":"/Jacket::Right","active":true,
                     "cloud":[[0,0],[0,5],[0,10],[6,10],[9,10]]},
                    {"uuid":2,"name":"Hand","path":"/Hand","active":true,
                     "cloud":[[10,10],[11,10],[10,40],[12,40]]},
                    {"uuid":3,"name":"Jacket::Hem::Right","path":"/Jacket::Hem::Right","active":true,
                     "cloud":[[10,10],[11,10],[9,11],[11,12]]},
                    {"uuid":4,"name":"Jacketed::Hem","path":"/Jacketed::Hem","active":true,
                     "cloud":[[10,10],[11,10],[9,11],[11,12]]},
                    {"uuid":5,"name":"Jacket::Cuff","path":"/Jacket::Cuff","active":true,
                     "cloud":[[10,10],[11,10],[9,11],[11,12]]},
                    {"uuid":6,"name":"Jacket::Hem","path":"/Jacket::Hem","active":true,
                     "cloud":[[10,40],[12,40],[9,42],[11,42]]},
                    {"uuid":7,"name":"Hem","path":"/Jacket/Hem","active":true,
                     "cloud":[[10,10],[11,10],[9,11],[11,12]]},
                    {"uuid":8,"name":"Jacket::String::R3","path":"/Jacket::String::R3","active":true,
                     "cloud":[[10,40],[12,40],[9,42],[11,42]]},
                    {"uuid":9,"name":"Jacket::String::R2","path":"/Jacket::String::R2","active":true,
                     "cloud":[[10,10],[11,10],[10,39],[12,39]]},
                    {"uuid":10,"name":"Jacket::String::L3","path":"/Jacket::String::L3","active":true,
                     "cloud":[[10,40],[12,40],[9,42],[11,42]]},
                    {"uuid":11,"name":"Jacket::String::R::4","path":"/Jacket::String::R::4","active":true,
                     "cloud":[[10,70],[12,70],[9,72],[11,72]]}
                ]})"));
            const auto classified=a::deterministic::evidence::ngRigClassifyMaterials(panel,
                a::json::ngParseAutoRigJson(a::framework::Text("{}")));
            const auto parts=classified.sourceIndexValue("materials").sourceArrayValue();
            for (const auto& [index,expected] : std::initializer_list<std::pair<int,const char*>>{
                    {2,"bodice"},{3,"hand"},{4,"sleeve"},{5,"hand"},{6,"bodice"},
                    {7,"hand"},{8,"bodice"},{9,"hand"},{10,"hand"}}) {
                if (parts[index].sourceIndexValue("role").as_string().view()!=expected)
                    throw std::runtime_error("Incorrect garment support for part "+std::to_string(index));
            }
            if (a::deterministic::contracts::ngRigUnsigned(parts[7].sourceIndexValue("garment_support_part"))!=9 ||
                parts[9].sourceObjectRef().if_contains("garment_support_part") ||
                parts[10].sourceObjectRef().if_contains("garment_support_part"))
                throw std::runtime_error("The continuation lost its supporting garment detail");
        }
        auto input = a::json::ngParseAutoRigJson(a::framework::Text(R"({
            "materials":[{"uuid":1,"name":"Body","path":"/Body","ancestors":[],
                "ancestor_ids":[],"active":true,"cloud":[[0,0],[1,0],[0,1]],
                "landmark_cloud":[[2,3],[4,5]],"draw_order_cloud":[],
                "alpha_runs_32":[],"alpha_runs_128":[],"source_order":0}],"groups":[]
        })"));
        if (argc > 1) {
            std::ifstream stream(argv[1]);
            input = a::json::ngParseAutoRigJson(a::framework::Text(
                std::string(std::istreambuf_iterator<char>(stream), {})));
        }
        auto storage = std::make_shared<a::deterministic::storage::RigStateStorage>();
        if (argc == 1) {
            nijigenerate::core::settings::SettingsJsonArray values;
            values.append(nijigenerate::core::settings::SettingsJsonValue(-0.0));
            for (int i = 0; i < 1000; ++i)
                values.append(nijigenerate::core::settings::SettingsJsonValue(
                    double(float(std::sin(double(i)) * std::pow(10.0, i % 25 - 12)))));
            input.sourceIndexAssignSlot("native_head_keys") = values;
        }
        const bool attachmentsOnly = argc > 3 && std::string(argv[3]) == "--attachments-only";
        const bool compiledInput = attachmentsOnly || (argc > 3 && std::string(argv[3]) == "--compile-classified");
        auto restored = compiledInput ? input : storage->restore(storage->snapshot(input, true));
        if (argc == 1 && a::deterministic::contracts::ngRigDigest(input.sourceIndexValue("native_head_keys")).view() !=
                a::deterministic::contracts::ngRigDigest(restored.sourceIndexValue("native_head_keys")).view()) {
            const auto before = input.sourceIndexValue("native_head_keys").as_array();
            const auto after = restored.sourceIndexValue("native_head_keys").as_array();
            for (std::size_t i = 0; i < before.size(); ++i) {
                if (std::bit_cast<std::uint64_t>(before[i].as_double()) != std::bit_cast<std::uint64_t>(after[i].as_double())) {
                    std::cerr << "Changed value " << i << ": " << std::setprecision(18) << before[i].as_double()
                        << " -> " << after[i].as_double() << " encoded="
                        << nijigenerate::core::settings::ngSettingsJsonString(before[i]) << '\n';
                    break;
                }
            }
            throw std::runtime_error("Restored native head keys changed digest");
        }
        const auto cloud = restored.sourceIndexValue("materials").sourceArrayValue()[0].sourceIndexValue("cloud");
        if (argc == 1 && (cloud.sourceArrayValue().size() != 3 || !cloud.sourceArrayValue()[0].is_array()))
            throw std::runtime_error("Restored point cloud lost its point dimensions");
        if (argc == 1) {
            const auto material = restored.sourceIndexValue("materials").sourceArrayValue()[0];
            const auto landmarks = material.sourceIndexValue("landmark_cloud").sourceArrayValue();
            if (landmarks.size() != 2 || landmarks[1].sourceArrayValue()[1].as_double() != 5.0 ||
                    !material.sourceIndexValue("draw_order_cloud").sourceArrayValue().empty())
                throw std::runtime_error("Restored secondary or empty point cloud changed");
        }
        const auto classified = compiledInput ? restored : a::deterministic::evidence::ngRigClassifyMaterials(restored,
            a::json::ngParseAutoRigJson(a::framework::Text("{}")), {});
        const bool classifyOnly = argc > 3 && std::string(argv[3]) == "--classify-only";
        if (argc > 2) {
            std::ofstream(std::string(argv[2]) + ".ear-pairs.json") <<
                nijigenerate::core::settings::ngSettingsJsonString(
                    a::deterministic::observation::ngRigPrepareLayeredEars(classified));
            if (attachmentsOnly) { std::cout << "Real attachment detection passed\n"; return 0; }
            if (!compiledInput) std::ofstream(std::string(argv[2]) + ".materials.json") <<
                nijigenerate::core::settings::ngSettingsJsonString(classified);
            if (!classifyOnly) {
            const auto evidence = a::deterministic::evidence::ngRigDeriveEvidence(classified);
            std::ofstream(std::string(argv[2]) + ".evidence.json") <<
                nijigenerate::core::settings::ngSettingsJsonString(evidence);
            }
        }
        if (argc > 3 && !classifyOnly) {
            const auto evidence = a::deterministic::evidence::ngRigDeriveEvidence(classified);
            const auto program = a::deterministic::program::ngRigCompileProgram(classified, evidence);
            std::ofstream(std::string(argv[2]) + ".program.json") <<
                nijigenerate::core::settings::ngSettingsJsonString(program);
        }
        std::cout << "Flat PSD classification passed\n";
    } catch (const nijigenerate::compat::Throwable& error) {
        std::cerr << error.msg.view() << " @ " << error.file.view() << ':' << error.line << '\n';
        return 1;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
