#pragma once

#include <nijigenerate/compat/phobos_string_hash.hpp>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace nijigenerate::commands::detail {

// Leave room for "mcp__ng__" in clients with a 64-character function name limit.
inline constexpr std::size_t mcpToolNameLimit = 55;

inline bool isMcpToolCharacter(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
        c == '_' || c == '-' || c == 0xaa || c == 0xb2 || c == 0xb3 || c == 0xb5 || c == 0xb9 ||
        c == 0xba || (c >= 0xbc && c <= 0xbe) || (c >= 0xc0 && c <= 0xd6) ||
        (c >= 0xd8 && c <= 0xf6) || c >= 0xf8;
}

inline std::string sanitizedMcpName(std::string_view id) {
    std::string name(id);
    for (auto& c : name) if (!isMcpToolCharacter(static_cast<unsigned char>(c))) c = '_';
    return name;
}

inline std::string publicMcpName(const std::string& name) {
    if (name.size() <= mcpToolNameLimit) return name;
    constexpr std::string_view setPrefix = "PsdDepthDialogCommand_SetPsdDepthDialog";
    if (name.starts_with(setPrefix)) {
        auto result = "PsdDepthDialog_Set" + name.substr(setPrefix.size());
        if (result.size() <= mcpToolNameLimit) return result;
    }
    if (name == "PsdDepthDialogCommand_ResetPsdDepthDialogLayerDepthTransform")
        return "PsdDepthDialog_ResetLayerDepthTransform";

    // Dynamic command keys and disambiguating class names can also exceed the budget.
    const auto suffix = "_" + std::to_string(compat::ngPhobosStringHash(name));
    return name.substr(0, mcpToolNameLimit - suffix.size()) + suffix;
}

struct McpToolName {
    std::string name;
    std::string legacy;
};

class McpToolNames {
    std::unordered_set<std::string> registered;
public:
    template<class ClassName> McpToolName add(std::string_view id, ClassName className) {
        auto legacy = sanitizedMcpName(id);
        auto name = publicMcpName(legacy);
        if (registered.contains(name) || registered.contains(legacy)) {
            legacy += "_" + sanitizedMcpName(className().view());
            name = publicMcpName(legacy);
            std::size_t suffix = 1;
            while (registered.contains(name) || registered.contains(legacy)) {
                legacy += "_" + std::to_string(suffix++);
                name = publicMcpName(legacy);
            }
        }
        registered.insert(name);
        if (name != legacy) registered.insert(legacy);
        return {std::move(name), std::move(legacy)};
    }
};

} // namespace nijigenerate::commands::detail
