#pragma once

#include <algorithm>
#include <iterator>
#include <list>
#include <mutex>
#include <random>
#include <string>
#include <string_view>
#include <utility>

namespace nijigenerate::api::mcp::http_transport::detail {

// One registry per listener lifetime. No session or bearer token is persisted.
class HttpSessions {
    struct Session {
        std::string id;
        std::string principal;
        bool legacyNjc;
    };
    static constexpr std::size_t capacity = 1024;
    std::list<Session> sessions_;
    std::mutex mutex_;

    static std::string generateId() {
        // Use OS-backed random_device on our supported toolchains, independently
        // of the deterministic random engine used by the rest of the application.
        std::random_device source;
        std::uniform_int_distribution<unsigned> byte(0, 255);
        constexpr char digits[] = "0123456789abcdef";
        std::string id(32, '0');
        for (std::size_t i = 0; i < id.size(); i += 2) {
            const auto value = byte(source);
            id[i] = digits[value >> 4];
            id[i + 1] = digits[value & 15];
        }
        return id;
    }

public:
    std::string open(std::string principal, bool legacyNjc) {
        auto id = generateId();
        const std::lock_guard lock(mutex_);
        while (std::any_of(sessions_.begin(), sessions_.end(),
                [&](const Session& s) { return s.id == id; })) id = generateId();
        // Each old njc process initializes independently and cannot send DELETE.
        // Reclaim those entries first when the bounded registry fills up.
        if (sessions_.size() == capacity) {
            auto oldest = std::find_if(sessions_.rbegin(), sessions_.rend(),
                [](const Session& s) { return s.legacyNjc; });
            if (oldest == sessions_.rend()) sessions_.pop_back();
            else sessions_.erase(std::prev(oldest.base()));
        }
        sessions_.push_front({id, std::move(principal), legacyNjc});
        return id;
    }

    // Routing is a read-only hint. The worker validates again in FIFO order
    // because a previously queued DELETE may invalidate the session.
    std::string resolve(std::string_view id, std::string_view principal, bool legacyNjc) {
        const std::lock_guard lock(mutex_);
        for (const auto& session : sessions_) {
            if (session.principal == principal &&
                (legacyNjc && id.empty() ? session.legacyNjc : session.id == id)) return session.id;
        }
        return {};
    }

    bool accept(std::string_view id, std::string_view principal) {
        const std::lock_guard lock(mutex_);
        const auto match = std::find_if(sessions_.begin(), sessions_.end(), [&](const Session& session) {
            return session.principal == principal && session.id == id;
        });
        if (match == sessions_.end()) return false;
        sessions_.splice(sessions_.begin(), sessions_, match);
        return true;
    }

    bool close(std::string_view id, std::string_view principal) {
        const std::lock_guard lock(mutex_);
        const auto match = std::find_if(sessions_.begin(), sessions_.end(), [&](const Session& session) {
            return session.id == id && session.principal == principal;
        });
        if (match == sessions_.end()) return false;
        sessions_.erase(match);
        return true;
    }

    void clear() {
        const std::lock_guard lock(mutex_);
        sessions_.clear();
    }
};

} // namespace nijigenerate::api::mcp::http_transport::detail
