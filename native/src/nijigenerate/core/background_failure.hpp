#pragma once

#include <nijigenerate/compat/retained_exception_message.hpp>
#include <nijigenerate/core/processing_checkpoint.hpp>
#include <cstdio>
#include <exception>

namespace nijigenerate::core {

// Report on the UI thread after joining. Reporting must never interrupt teardown.
inline compat::RetainedString ngReportBackgroundFailure(const char* operation, std::exception_ptr failure) noexcept {
    const auto fallback = compat::RetainedString::fromStaticLiteral("Unknown background task failure");
    auto message = fallback;
    try {
        if (failure) std::rethrow_exception(failure);
    } catch (const processing::Canceled&) {
        message = compat::RetainedString::fromStaticLiteral("Canceled");
    } catch (const compat::Throwable& error) {
        message = error.msg;
    } catch (const std::exception& error) {
        try {
            message = compat::ngRetainExceptionMessage(error);
        } catch (...) {
            message = fallback;
        }
    } catch (...) {
        message = fallback;
    }
    if (message.empty()) message = fallback;
    const auto text = message.view();
    std::fprintf(stderr, "%s: %.*s\n", operation, static_cast<int>(text.size()), text.data());
    return message;
}

} // namespace nijigenerate::core
