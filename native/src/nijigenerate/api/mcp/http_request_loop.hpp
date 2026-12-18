#pragma once
// HTTP/1 request/exchange integration derives from vibe.http.internal.http1.server.
// Copyright 2012-2024 Sönke Ludwig; authors Sönke Ludwig, Jan Krüger, Ilya Shipunov.
// Eventcore socket read/write state: Copyright (c) 2016-2018 Sönke Ludwig.
// MIT license; full text is retained in port/licenses/mcp-http-transport.txt.

#include <nijigenerate/compat/throwable.hpp>
#include <nijigenerate/compat/scope_exit.hpp>
#include "http_request_url.hpp"
#include "http_request_header.hpp"
#include "http_chunk_writer.hpp"
#include "http_auth_time.hpp"
#include "http_task_runtime.hpp"
#include <boost/asio.hpp>
#include <boost/beast.hpp>
#include <chrono>
#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <iterator>
#include <memory>
#include <limits>
#include <new>
#include <stdexcept>
#include <span>
#include <string>
#include <system_error>
#include <utility>

namespace nijigenerate::api::mcp::http_transport::detail {
namespace asio = boost::asio;
namespace http = boost::beast::http;
using Tcp = asio::ip::tcp;
using Error = boost::system::error_code;
// The source captures UTC time before parsing, then caches the formatted date
// per thread until strictly after the next second. Calendar arithmetic avoids
// platform-specific gmtime variants and locale-dependent date names.
inline const std::string& responseDate(SourceSysTime time) {
    using namespace std::chrono;
    static thread_local auto nextUpdate = SourceSysTime::fromStdTime(std::numeric_limits<std::int64_t>::min());
    static thread_local std::string cached;
    if (time <= nextUpdate) return cached;
    static constexpr const char* days[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static constexpr const char* months[] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    // Split before changing epochs: subtracting the Unix epoch from an extreme
    // signed stdTime would overflow even though its calendar day is representable.
    constexpr std::int64_t ticksPerSecond = 10'000'000;
    constexpr std::int64_t ticksPerDay = 86400 * ticksPerSecond;
    auto dayIndex = time.stdTime() / ticksPerDay;
    auto dayTicks = time.stdTime() % ticksPerDay;
    if (dayTicks < 0) { --dayIndex; dayTicks += ticksPerDay; }
    const auto date = sys_days{year{1}/January/1} + std::chrono::days(dayIndex);
    const year_month_day calendar(date);
    const hh_mm_ss clock{seconds(dayTicks / ticksPerSecond)};
    const auto decimal2 = [](unsigned number) {
        return std::string{char('0' + number / 10), char('0' + number % 10)};
    };
    auto rendered = std::string(days[weekday(date).c_encoding()]) + ", " + decimal2(unsigned(calendar.day()))
        + " " + months[unsigned(calendar.month()) - 1] + " " + std::to_string(int(calendar.year()))
        + " " + decimal2(unsigned(clock.hours().count())) + ":" + decimal2(unsigned(clock.minutes().count()))
        + ":" + decimal2(unsigned(clock.seconds().count())) + " GMT";
    // CacheTime.update adds one second before clearing fractional seconds.
    const auto next = time + seconds(1);
    auto fraction = next.stdTime() % ticksPerSecond;
    if (fraction < 0) fraction += ticksPerSecond;
    nextUpdate = SourceSysTime::fromStdTime(std::bit_cast<std::int64_t>(
        static_cast<std::uint64_t>(next.stdTime()) - static_cast<std::uint64_t>(fraction)));
    cached = std::move(rendered);
    return cached;
}


class SourceHTTPOutputStream {
public:
    virtual ~SourceHTTPOutputStream() = default;
    virtual void write(std::string_view bytes) = 0;
    virtual void flush() = 0;
    void writeEvent(std::string bytes) { write(bytes); flush(); }
};
// The selected nullSink is one real NullOutputStream per OS thread. In
// particular, all HEAD responses share its identity rather than their socket.
class SourceNullOutputStream final : public SourceHTTPOutputStream {
public:
    void write(std::string_view) override {}
    void flush() override {}
};
inline std::shared_ptr<SourceHTTPOutputStream> sourceNullOutputStream() {
    static thread_local auto sink = std::make_shared<SourceNullOutputStream>();
    return sink;
}

// Response fields retain InetHeaderMap insertion order and counted bytes.
class SourceResponseHeaders {
    SourceHTTPHeaders fields_;
    static std::string_view name(http::field field) {
        const auto text = http::to_string(field);
        return {text.data(), text.size()};
    }
public:
    bool contains(http::field field) const { return fields_.find(name(field)) != nullptr; }
    void set(std::string_view key, std::string_view value) {
        fields_.setFirst(compat::RetainedString(std::string(key)),
            compat::RetainedString(std::string(value)));
    }
    void set(http::field field, std::string_view value) { set(name(field), value); }
    void erase(http::field field) {
        SourceHTTPHeaders remaining;
        bool removed = false;
        fields_.forEach([&](UrlString key, UrlString value) {
            if (!removed && request_header_source::equalName(key.view(), name(field))) removed = true;
            else remaining.addField(key, value);
        });
        fields_ = std::move(remaining);
    }
    void clear() { fields_ = {}; }
    template<class Visitor> void forEach(Visitor&& visitor) const {
        fields_.forEach(std::forward<Visitor>(visitor));
    }
};

// Real socket write state shared by heartbeat and broadcast tasks.
class Connection : public std::enable_shared_from_this<Connection> {
    struct HeaderInput {
        std::string_view bytes;
        std::span<const std::uint8_t> peek() {
            return {reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()};
        }
        bool empty() const { return bytes.empty(); }
        void readExact(std::span<std::uint8_t> dest) {
            if (bytes.size() < dest.size()) throw std::runtime_error("Incomplete HTTP header");
            std::copy_n(bytes.begin(), dest.size(), dest.begin());
            bytes.remove_prefix(dest.size());
        }
        void skip(std::size_t count) {
            if (bytes.size() < count) throw std::runtime_error("Incomplete HTTP header");
            bytes.remove_prefix(count);
        }
    };
    struct ChunkOutput {
        Connection* connection;
        void writeExact(std::span<const std::uint8_t> bytes) {
            connection->writeBytes(std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
        }
        // The selected TCPConnection.flush has no buffered-output operation.
        void flush() noexcept {}
    };
    std::shared_ptr<SourceChunkedOutputStream<ChunkOutput>> chunkOutput_;
    class RetainedOutputStream final : public SourceHTTPOutputStream {
        std::shared_ptr<Connection> connection_;
        std::shared_ptr<SourceChunkedOutputStream<ChunkOutput>> chunk_;
    public:
        RetainedOutputStream(std::shared_ptr<Connection> connection,
            std::shared_ptr<SourceChunkedOutputStream<ChunkOutput>> chunk)
            : connection_(std::move(connection)), chunk_(std::move(chunk)) {}
        void write(std::string_view bytes) override {
            if (chunk_) chunk_->write(bytes);
            else connection_->writeBytes(std::string(bytes));
        }
        void flush() override { if (chunk_) chunk_->flush(); }
    };
    bool headResponse_ = false;
    unsigned responseVersion_ = 11;
public:
    // Only the listener touches the socket. Workers see a complete request
    // and accumulate a response, except for back-pressured SSE writes.
    bool chunked = false;
    std::size_t contentLength = 0;
    std::string routedSession;
    std::string output;
    std::function<void(std::string)> streamWrite;
    SourceRequestHeader request;
    std::string body;
    RequestUrl url;
    unsigned status = 200;
    SourceResponseHeaders headers;
    bool streaming = false;
    bool responseStarted = false;
    Connection() = default;
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;
    bool persistent() const {
        const auto found = request.headers.find("Connection");
        const bool keepAlive = found && request_header_source::equalName(found->view(), "keep-alive");
        // HTTPRequest.persistent compares the complete field value, rather
        // than recognizing a token within a comma-separated Connection list.
        if (request.httpVersion == SourceHTTPVersion::HTTP_1_0) return keepAlive;
        return request.httpVersion == SourceHTTPVersion::HTTP_1_1 && (!found || keepAlive);
    }
    void read(std::string_view bytes, SourceSysTime requestTime) {
        HeaderInput reader{bytes};
        httpSourceLog(SourceLogLevel::trace, "reading request..");
        parseRequestHeader(request, reader, 8192, 4096);
        httpSourceLog(SourceLogLevel::trace, "Got request header.");
        validateRequestHost(request.headers.get("Host").view(), sourceHTTPVersionNumber(request.httpVersion));

        if (const auto length = request.headers.find("Content-Length")) {
            const auto size = requestContentLength(length->view());
            if (size > 2097152)
                throw HTTPStatusException(400,
                    compat::RetainedString::fromStaticLiteral("Request size too big"), 223);
            contentLength = static_cast<std::size_t>(size);
        } else if (const auto encoding = request.headers.find("Transfer-Encoding")) {
            if (!request_header_source::equalName(encoding->view(), "chunked"))
                throw HTTPStatusException(400,
                    compat::RetainedString::fromStaticLiteral("Bad Request"), 226);
            chunked = true;
        }
        url = parseRequestUrl(request.requestURI);
        // Wire-compatible defaults for the project's selected vibe-core 2.13.1.
        headResponse_ = request.method == SourceHTTPMethod::HEAD;
        headers.set(http::field::server, "vibe.d/2.13.1");
        headers.set(http::field::date, responseDate(requestTime));
        if (persistent()) headers.set(http::field::keep_alive, "timeout=10");
        responseVersion_ = sourceHTTPVersionNumber(request.httpVersion);
    }
    void writeBytes(std::string bytes) {
        if (bytes.empty()) return;
        if (streaming) streamWrite(std::move(bytes));
        else if (output.empty()) output = std::move(bytes);
        else output.append(bytes);
    }
    void writeHeader() {
#ifndef NDEBUG
        if (responseStarted) throw compat::ngStaticError<compat::AssertError>(
            compat::RetainedString::fromStaticLiteral("Try to write header after body has already begun."),
            compat::RetainedString::fromStaticLiteral("vibe/http/internal/http1/server.d"), 606);
        if (responseVersion_ == 10 && status < 200) throw compat::ngStaticError<compat::AssertError>(
            compat::RetainedString::fromStaticLiteral("Informational status codes aren't supported by HTTP/1.0."),
            compat::RetainedString::fromStaticLiteral("vibe/http/internal/http1/server.d"), 607);
#endif
        if (status >= 200) responseStarted = true;
        ChunkOutput sink{this};
        chunk_writer_source::StreamOutputRange<ChunkOutput, 1024> range(sink);
        compat::ngRunWithScopeExit([&] {
            httpSourceLog(SourceLogLevel::trace, "---------------------");
            httpSourceLog(SourceLogLevel::trace, "HTTP server response:");
            httpSourceLog(SourceLogLevel::trace, "---------------------");
            range.put(responseVersion_ == 10 ? "HTTP/1.0 " : "HTTP/1.1 ");
            range.put(std::to_string(status));
            range.put(" ");
            range.put(sourceHTTPStatusText(static_cast<std::int32_t>(status)).view());
            range.put("\r\n");
            httpSourceLog(SourceLogLevel::trace, "%s %d %s", [&] {
                return std::tuple(responseVersion_ == 10 ? "HTTP/1.0" : "HTTP/1.1", status,
                    sourceHTTPStatusText(static_cast<std::int32_t>(status)));
            });
            headers.forEach([&](UrlString key, UrlString value) {
                range.put(key.view());
                range.put(": ");
                range.put(value.view());
                range.put("\r\n");
                httpSourceLog(SourceLogLevel::trace, "%s: %s", [&] { return std::tuple(key, value); });
            });
            httpSourceLog(SourceLogLevel::trace, "---------------------");
            range.put("\r\n");
        }, [&] { range.finishScope(); });
    }
    void writeBody(std::string payload) {
        if (!headers.contains(http::field::content_type))
            headers.set(http::field::content_type, "text/plain; charset=UTF-8");
        headers.set(http::field::content_length, std::to_string(payload.size()));
        writeHeader();
        if (!headResponse_) writeBytes(std::move(payload));
    }
    void startStream() {
        if (headResponse_ || responseVersion_ > 10) headers.set(http::field::transfer_encoding, "chunked");
        else headers.erase(http::field::connection);
        writeHeader();
        if (!headResponse_ && responseVersion_ > 10)
            chunkOutput_ = std::make_shared<SourceChunkedOutputStream<ChunkOutput>>(ChunkOutput{this});
        streaming = true;
        streamWrite(std::move(output));
        output.clear();
    }
    std::shared_ptr<SourceHTTPOutputStream> bodyWriter() {
        if (!streaming) startStream();
        if (headResponse_) return sourceNullOutputStream();
        return std::make_shared<RetainedOutputStream>(shared_from_this(), chunkOutput_);
    }
    void finishStream() {
        if (streaming && responseVersion_ > 10 && !headResponse_) {
            const auto writer = chunkOutput_;
            writer->finalize();
        }
    }
};
} // namespace nijigenerate::api::mcp::http_transport::detail
