#pragma once
#include <stop_token>

namespace nijigenerate::api::mcp::http_transport {
std::stop_token ngRequestStopToken() noexcept;
}
