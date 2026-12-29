#include "server_state.hpp"
#include <nijigenerate/commands/mcp_tool_name.hpp>

namespace nijigenerate::api::mcp::server {
namespace detail {
constinit bool gServerStarted = false;
constinit std::atomic<bool> gServerThreadExited{false};
constinit std::uint16_t gServerPort = 8088;
constinit bool gServerEnabled = false;
constinit bool gLoadHookRegistered = false;

bool _mcpValidToolName(std::string_view text) {
    if (text.empty() || text.size() > commands::detail::mcpToolNameLimit) return false;
    for (unsigned char c : text) if (!commands::detail::isMcpToolCharacter(c)) return false;
    return true;
}
}

namespace {
// Preserve the original translation-unit names as aliases to the real storage.
using detail::gServerStarted;
using detail::gServerThreadExited;
using detail::gServerPort;
using detail::gServerEnabled;
using detail::gLoadHookRegistered;
using detail::_mcpValidToolName;
}
}
