#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

// URI decoding derives from Phobos std.uri (Walter Bright).
// Copyright The D Language Foundation 2000 - 2009. Boost Software License 1.0.
// Form decoding follows vibe.textfilter.urlencode (Jan Krueger, Soenke Ludwig).
// Copyright 2012-2015 Soenke Ludwig. MIT license.
// HTTP/1 request integration: Copyright 2012-2024 Sönke Ludwig.
// Authors: Sönke Ludwig, Jan Krüger, Ilya Shipunov. MIT license.
// See port/licenses/mcp-http-transport.txt for the retained license texts.
#include "http_transport.hpp"
#include "http_request_loop.hpp"
#include "http_error_body.hpp"
#include "http_auth_time.hpp"
#include "http_route_match.hpp"
#include "http_sessions.hpp"
#include "http_event_runtime.hpp"
#include "http_source_log.hpp"
#include <nijigenerate/api/mcp/auth.hpp>
#include <nijigenerate/api/mcp/resource_listing.hpp>
#include <nijigenerate/api/mcp/task/task.hpp>
#include <nijigenerate/compat/json_stringify.hpp>
#include <nijigenerate/compat/default_random.hpp>
#include <nijigenerate/compat/throwable.hpp>
#include <nijigenerate/compat/out_of_memory_error.hpp>
#include <nijigenerate/compat/uri_exception.hpp>
#include <nijigenerate/compat/assert_error.hpp>
#include <nijigenerate/compat/array_range_error.hpp>
#include <nijigenerate/compat/scope_exit.hpp>
#include <nijigenerate/compat/phobos_unicode_exception.hpp>
#include <nijigenerate/compat/phobos_unicode_cursor.hpp>
#include <nijigenerate/compat/phobos_unsigned_conversion.hpp>
#include <nijigenerate/compat/slice.hpp>
#include <nijigenerate/compat/phobos_string_hash.hpp>
#include <common/resource_key_map.hpp>
#include <common/object_key_policy.hpp>
#include <compat/source_allocator.hpp>
#include <nijigenerate/autorig/detail/json_first_pass_reader.hpp>
#include <nijigenerate/autorig/deterministic/detail/sha256.hpp>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <atomic>
#include <functional>
#include <new>
#include <optional>
#include <source_location>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace nijigenerate::api::mcp::http_transport {
namespace {
using Json = JsonValue;
using Object = core::settings::SettingsJsonObject;
using Array = core::settings::SettingsJsonArray;
using Clock = detail::SourceAuthClock;
using Connection = detail::Connection;
using RequestTask = detail::RequestTask;
using Error = detail::Error;
using detail::SourceLogLevel;
using detail::httpSourceLog;
using Tcp = detail::Tcp;
namespace asio = boost::asio;
namespace http = boost::beast::http;
void prepareHttpClassInfo() {
    static const bool registered = [] {
        using nicxlive::core::d_runtime::ngRegisterObjectClassName;
        ngRegisterObjectClassName(typeid(HttpTransport), compat::RetainedString::fromStaticLiteral(
            "nijigenerate.api.mcp.http_transport.HttpTransport"));
        ngRegisterObjectClassName(typeid(ExtMCPServer), compat::RetainedString::fromStaticLiteral(
            "nijigenerate.api.mcp.http_transport.ExtMCPServer"));
        return true;
    }();
    (void)registered;
}
struct StringHash {
    std::size_t operator()(const String& value) const noexcept {
        return compat::ngPhobosStringHash(value.view());
    }
};
struct StringEqual {
    bool operator()(const String& left, const String& right) const noexcept {
        return left.view() == right.view();
    }
};
template<class V> using StringMap = nicxlive::core::common::ResourceKeyMap<String, V,
    StringHash, StringEqual>;
using Form = StringMap<String>;
compat::RetainedString comparisonMessage(compat::RetainedString className) {
    try {
        std::string message = "need opCmp for class ";
        message += className.view();
        return compat::RetainedString(std::move(message));
    } catch (const std::bad_alloc&) {
        throw compat::ngStaticError<compat::OutOfMemoryError>(std::source_location::current());
    } catch (const std::length_error&) {
        throw compat::ngStaticError<compat::OutOfMemoryError>(std::source_location::current());
    }
}
template<std::size_t N> String literal(const char (&value)[N]) {
    return compat::RetainedString::fromStaticLiteral(value);
}
template<class F> bool attempt(F&& fn) {
    try { fn(); return true; }
    catch (const std::bad_alloc&) { throw; }
    catch (const std::exception&) { return false; }
}
struct JsonMember {
    String key;
    Json value;
    template<std::size_t N> JsonMember(const char (&name)[N], Json content)
        : key(literal(name)), value(std::move(content)) {}
};
struct JsonLiteralString {
    String value;
    template<std::size_t N> JsonLiteralString(const char (&text)[N]) : value(literal(text)) {}
};
Json object(std::initializer_list<JsonMember> values) {
    Object result;
    for (auto& [key, value] : values) result[key] = value;
    return Json(result);
}
Json strings(std::initializer_list<JsonLiteralString> values) {
    Array result;
    for (const auto& value : values) result.append(Json(value.value));
    return Json(result);
}
template<std::size_t N, std::size_t M = 1>
String get(const Form& form, const char (&key)[N], const char (&fallback)[M] = "") {
    auto found = form.find(literal(key));
    return found == form.end() ? literal(fallback) : found->second;
}
String header(const Connection& c, std::string_view name) {
    return c.request.headers.get(name);
}
std::optional<std::string_view> sessionId(const Connection& c) {
    std::optional<std::string_view> id;
    c.request.headers.forEach([&](const auto& key, const auto& value) {
        if (!detail::request_header_source::equalName(key.view(), "Mcp-Session-Id")) return;
        // A duplicate or empty header is invalid, never a headerless request.
        id = id ? std::string_view{} : value.view();
    });
    return id;
}
const Json* jsonMember(const Json* object, std::string_view key) {
    return object && object->is_object() ? object->as_object().if_contains(key) : nullptr;
}
bool jsonStringEquals(const Json* object, std::string_view key, std::string_view value) {
    const auto* item = jsonMember(object, key);
    return item && item->is_string() && item->as_string().view() == value;
}
bool legacyNjcInitialize(const Json& message) {
    const auto* params = jsonMember(&message, "params");
    return jsonStringEquals(params, "protocolVersion", "2024-11-05") &&
        jsonStringEquals(jsonMember(params, "clientInfo"), "name", "njc");
}
bool legacyNjcRequest(const Connection& c) {
    // Older njc builds open a new socket per call and cannot send the session header.
    return !c.request.headers.find("MCP-Protocol-Version") &&
        !c.request.headers.find("User-Agent") &&
        header(c, "Accept").view() == "application/json" &&
        header(c, "Content-Type").view() == "application/json" &&
        detail::request_header_source::equalName(header(c, "Connection").view(), "close");
}
std::string stringify(Json value) { return std::string(compat::ngJsonStringify(value).view()); }
String readBodyUTF8(Connection& connection) {
    auto bytes = std::move(connection.body);
    connection.body.clear();
    const auto text = std::string_view(bytes);
    compat::phobos::detail::UnicodeCursor<std::string_view, char> cursor(text);
    while (!cursor.empty()) { (void)cursor.front(); cursor.popFront(); }
    if (text.empty()) return String{};
    // readAllUTF8 owns immutable stream bytes; a later keep-alive request must
    // not replace storage retained by an approval request or a parsed value.
    const bool hasBom = text.starts_with("\xef\xbb\xbf");
    String result(std::move(bytes));
    return hasBom ? result.slice(3, result.size()) : result;
}
void writeDefaultError(Connection& connection, unsigned status,
    std::optional<compat::RetainedString> message = std::nullopt,
    compat::RetainedString debugMessage = {}) {
#ifndef NDEBUG
    if (connection.responseStarted) throw compat::ngStaticError<compat::AssertError>(
        compat::RetainedString::fromStaticLiteral("Assertion failure"),
        compat::RetainedString::fromStaticLiteral("vibe/http/internal/http1/server.d"), 123);
#endif
    const auto bodyMessage = message ? std::move(*message)
        : detail::sourceHTTPStatusText(static_cast<std::int32_t>(status));
    connection.status = status;
    const auto body = detail::sourceHTTPErrorBody(static_cast<std::int32_t>(status),
        bodyMessage, std::move(debugMessage));
    connection.writeBody(std::string(body.view()));
#ifndef NDEBUG
    if (!connection.responseStarted) throw compat::ngStaticError<compat::AssertError>(
        compat::RetainedString::fromStaticLiteral("Assertion failure"),
        compat::RetainedString::fromStaticLiteral("vibe/http/internal/http1/server.d"), 138);
#endif
}
compat::RetainedString exceptionDebug(const std::exception& error) {
#ifndef NDEBUG
    if (const auto* original = dynamic_cast<const compat::Throwable*>(&error))
        return detail::sourceHTTPThrowableDebug(*original);
    // Native I/O exceptions keep their actual diagnostic; do not invent a D
    // source type or a captured stack trace that this provider does not supply.
    return detail::sourceSanitizeUTF8(compat::RetainedString(error.what()));
#else
    (void)error;
    return {};
#endif
}
String exceptionMessage(const std::exception& error) {
    if (const auto* original = dynamic_cast<const compat::Throwable*>(&error)) return original->msg;
    return String(error.what());
}
template<std::size_t N>
compat::URIException uriException(const char (&message)[N], std::size_t line) {
    return compat::URIException(compat::RetainedString::fromStaticLiteral(message),
        compat::RetainedString::fromStaticLiteral("std/uri.d"), line);
}
std::string decodeComponent(std::string_view text, bool formPlus = false) {
    // std.uri.URI_Decode(char[], 0), then std.utf.encode. The source decodes
    // percent-encoded scalars separately and treats raw bytes as scalar values.
    auto hex = [](unsigned char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    };
    if (formPlus) {
        const auto invalidPercent = [](std::size_t line) {
            throw compat::ThrowableException(
                compat::RetainedString::fromStaticLiteral("invalid percent encoding"),
                compat::RetainedString::fromStaticLiteral("vibe/textfilter/urlencode.d"), line);
        };
        std::string out;
        for (std::size_t i = 0; i < text.size(); ++i) {
            if (text[i] == '%') {
                if (text.size() - i < 3)
                    invalidPercent(169);
                auto high = hex(text[i + 1]), low = hex(text[i + 2]);
                if (high < 0) {
                    // filterURLDecode first calls parse!int(hex, 16). No digit
                    // produces ConvException; a parsed prefix followed by a
                    // non-digit instead fails the subsequent enforce.
                    const auto input = text.substr(i + 1, 2);
                    const auto length = compat::phobos::ngUnexpectedScalarLength(input);
                    const auto shown = input.front() == '\n' ? std::string("\\n")
                        : std::string(input.substr(0, length));
                    throw compat::phobos::ConvException(
                        compat::RetainedString("Unexpected '" + shown + "' when converting from type string to type int"),
                        compat::RetainedString::fromStaticLiteral("std/conv.d"), 2915);
                }
                if (low < 0)
                    invalidPercent(172);
                out += char((high << 4) | low); i += 2;
            } else out += text[i] == '+' ? ' ' : text[i];
        }
        return out;
    }
    auto appendScalar = [](std::string& out, std::uint32_t c) {
        if (c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff)) {
            compat::UTFException failure(compat::RetainedString(c > 0x10ffff
                ? "Encoding an invalid code point in UTF-8" : "Encoding a surrogate code point in UTF-8"),
                compat::RetainedString::fromStaticLiteral("std/utf.d"), 2311);
            failure.setSequence(std::span<const std::uint32_t>(&c, 1));
            throw failure;
        }
        if (c < 0x80) out += char(c);
        else if (c < 0x800) { out += char(0xc0 | (c >> 6)); out += char(0x80 | (c & 63)); }
        else if (c < 0x10000) {
            out += char(0xe0 | (c >> 12)); out += char(0x80 | ((c >> 6) & 63)); out += char(0x80 | (c & 63));
        } else {
            out += char(0xf0 | (c >> 18)); out += char(0x80 | ((c >> 12) & 63));
            out += char(0x80 | ((c >> 6) & 63)); out += char(0x80 | (c & 63));
        }
    };
    auto uriByte = [&](std::size_t offset, std::size_t line) {
        auto high = hex(text[offset]), low = hex(text[offset + 1]);
        if (high < 0 || low < 0)
            throw uriException("Expected two hexadecimal digits after '%'", line);
        return (high << 4) | low;
    };
    std::vector<std::uint32_t> scalars;
    scalars.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        std::uint32_t scalar = static_cast<unsigned char>(text[i]);
        if (text[i] == '%') {
            if (text.size() - i < 3) throw uriException("Unexpected end of URI", 226);
            auto byte = uriByte(i + 1, 228); i += 2;
            scalar = byte;
            if (byte & 0x80) {
                unsigned count = 1;
                while (count <= 4 && ((byte << count) & 0x80)) ++count;
                if (count > 4) throw uriException("UTF-32 code point size too large", 242);
                if (count < 2) throw uriException("UTF-32 code point size too small", 246);
                scalar = byte & ((1u << (7 - count)) - 1);
                if (text.size() - i <= 3 * (count - 1))
                    throw uriException("UTF-32 unaligned String", 255);
                for (unsigned j = 1; j < count; ++j) {
                    if (text[i + 1] != '%') throw uriException("Expected: '%'", 260);
                    byte = uriByte(i + 2, 262); i += 3;
                    if ((byte & 0xc0) != 0x80)
                        throw uriException("Incorrect UTF-32 multi-byte sequence", 265);
                    scalar = (scalar << 6) | (byte & 63);
                }
                if (scalar > 0x10ffff) throw uriException("Unknown UTF-32 code point", 270);
            }
        }
        scalars.push_back(scalar);
    }
    // URI_Decode completes before std.utf.encode starts. A later malformed
    // escape therefore wins over an earlier surrogate scalar encoding error.
    std::string out;
    for (auto scalar : scalars) appendScalar(out, scalar);
    return out;
}
Form parseForm(String storage, bool query = false) {
    Form out;
    auto body = storage.view();
    std::vector<std::string_view> tokenPairs;
    if (!query && !body.empty()) {
        // std.array.split builds the complete descriptor array before the
        // token endpoint starts decoding. A trailing separator retains an
        // empty final element, unlike an initially empty input.
        auto remaining = body;
        for (;;) {
            const auto separator = remaining.find('&');
            tokenPairs.push_back(remaining.substr(0, separator));
            if (separator == remaining.npos) break;
            remaining.remove_prefix(separator + 1);
        }
    }
    std::size_t tokenIndex = 0;
    std::size_t offset = 0;
    while (query ? !body.empty() : tokenIndex < tokenPairs.size()) {
        auto amp = query ? body.find_first_of("&;") : body.npos;
        auto pair = query ? body.substr(0, amp) : tokenPairs[tokenIndex++];
#ifndef NDEBUG
        if (!query && pair.empty()) throw compat::ngStaticError<compat::AssertError>(
            compat::RetainedString::fromStaticLiteral("Attempting to fetch the front of an empty splitter."),
            compat::RetainedString::fromStaticLiteral("std/algorithm/iteration.d"), 5972);
#endif
        auto eq = pair.find('=');
        auto key = pair.substr(0, eq);
        auto value = eq == pair.npos ? std::string_view{} : pair.substr(eq + 1);
        // The D token endpoint uses splitter("=").front, not the entire tail.
        if (!query) value = value.substr(0, value.find('='));
        const auto decode = [&](std::string_view input) -> String {
            // Vibe formDecode returns its input descriptor unchanged when it
            // contains neither percent nor plus; preserve the actual subview.
            if (query && input.find_first_of("%+") == input.npos) {
                if (!input.data()) return literal("");
                const auto first = offset + static_cast<std::size_t>(input.data() - body.data());
                return storage.slice(first, first + input.size());
            }
            if (!query && input.empty()) return String{};
            auto decoded = decodeComponent(input, query);
            // StringSliceAppender keeps a prefix view while every emitted byte
            // matches the original prefix, even when an escape was consumed:
            // formDecode("%25") retains the original first '%' byte.
            if (query && !input.empty() && input.starts_with(decoded)) {
                const auto first = offset + static_cast<std::size_t>(input.data() - body.data());
                return storage.slice(first, first + decoded.size());
            }
            return String(std::move(decoded));
        };
        if (query) {
            auto decodedKey = decode(key), decodedValue = decode(value);
            if (!out.contains(decodedKey)) out[decodedKey] = decodedValue;
        } else {
            // Selected LDC 1.41 extracts AA key calls, then value calls, before
            // insertion. C++ assignment spelling alone evaluates the RHS first.
            auto decodedKey = decode(key);
            auto decodedValue = decode(value);
            out[decodedKey] = decodedValue;
        }
        if (!query) continue;
        if (amp == body.npos) break;
        offset += amp + 1;
        body.remove_prefix(amp + 1);
    }
    return out;
}
String b64url(std::span<const std::uint8_t> data) {
    // Phobos std.base64 array encoding, Copyright Masahiro Nakagawa 2010-.
    // BSL-1.0 permission/disclaimer: port/licenses/mcp-http-transport.txt.
    constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    const auto blocks = data.size() / 3, remain = data.size() % 3;
    std::string out(blocks * 4 + (remain == 0 ? 0 : remain == 1 ? 2 : 3), static_cast<char>(0xff));
    if (data.empty()) return {};
    std::size_t input = 0, output = 0;
    for (std::size_t block = 0; block < blocks; ++block) {
        const auto bits = std::uint32_t(data[input]) << 16
            | std::uint32_t(data[input + 1]) << 8 | data[input + 2];
        out[output++] = alphabet[bits >> 18];
        out[output++] = alphabet[(bits >> 12) & 63];
        out[output++] = alphabet[(bits >> 6) & 63];
        out[output++] = alphabet[bits & 63];
        input += 3;
    }
    if (remain) {
        const auto bits = std::uint32_t(data[input]) << 16
            | (remain == 2 ? std::uint32_t(data[input + 1]) << 8 : 0);
        out[output++] = alphabet[bits >> 18];
        out[output++] = alphabet[(bits >> 12) & 63];
        if (remain == 2) out[output++] = alphabet[(bits >> 6) & 63];
    }
    return String(std::move(out));
}
String sha256_b64url(String input) {
    std::array<std::uint8_t, 32> result{};
    autorig::deterministic::contracts::detail::Sha256 hash;
    hash.put({reinterpret_cast<const std::uint8_t*>(input.data()), input.size()});
    result = hash.finish();
    return b64url(result);
}
String randToken(String prefix) {
    std::array<std::uint8_t, 32> data{};
    auto& random = compat::ngDefaultRandom();
    for (auto& byte : data) { byte = static_cast<std::uint8_t>(random.front()); random.popFront(); }
    const auto encoded = b64url(data);
    std::string combined(prefix.size() + encoded.size(), static_cast<char>(0xff));
    if (!prefix.empty()) std::copy_n(prefix.data(), prefix.size(), combined.data());
    std::copy_n(encoded.data(), encoded.size(), combined.data() + prefix.size());
    return String(std::move(combined));
}
Object& resourceDescriptionObject(Json& value) {
    if (!value.is_object()) throw core::settings::SettingsJsonError(
        literal("JSONValue is not an object").retainedString(), literal("std/json.d").retainedString(), 305);
    auto& object = value.as_object();
    if (object.isOrdered()) throw core::settings::SettingsJsonError(
        literal("JSONValue object is ordered, cannot return by ref").retainedString(),
        literal("std/json.d").retainedString(), 307);
    return object;
}
// opIndex retains objectNoRef's actual AA, including its temporary ordered conversion.
struct ResourceDescriptionIndex {
    Object object;
    Json* value;
    ResourceDescriptionIndex(Json& owner, String key) {
        if (!owner.is_object()) throw core::settings::SettingsJsonError(
            literal("JSONValue is not an object").retainedString(), literal("std/json.d").retainedString(), 337);
        const auto source = owner.as_object();
        if (source.isOrdered()) {
            const auto pairs = source.orderedMembers();
            for (const auto pair : pairs) object[pair.name] = pair.item;
        } else object = source;
        value = object.if_contains(key.view());
        if (!value) {
            std::string message("Key not found: ");
            message.append(key.view());
            throw core::settings::SettingsJsonError(
                compat::RetainedString(std::move(message)), literal("std/json.d").retainedString(), 806);
        }
    }
};
void stripResourceMetadataDescriptions(Json& response, Json& request) {
    const auto methodKey = literal("method");
    const auto resultKey = literal("result");
    if (!request.is_object() || !resourceDescriptionObject(request).if_contains(methodKey.view())) return;
    if (!ResourceDescriptionIndex(request, methodKey).value->is_string()) return;
    String listKey;
    {
        const auto method = ResourceDescriptionIndex(request, methodKey).value->as_string();
        if (method.view() == "resources/list") listKey = literal("resources");
        else if (method.view() == "resources/templates/list") listKey = literal("resourceTemplates");
        else return;
    }
    if (!response.is_object() || !resourceDescriptionObject(response).if_contains(resultKey.view())) return;
    if (!ResourceDescriptionIndex(response, resultKey).value->is_object()) return;
    {
        auto result = ResourceDescriptionIndex(response, resultKey);
        if (!resourceDescriptionObject(*result.value).if_contains(listKey.view())) return;
    }
    {
        auto result = ResourceDescriptionIndex(response, resultKey);
        if (!ResourceDescriptionIndex(*result.value, listKey).value->is_array()) return;
    }
    auto entries = [&] {
        auto result = ResourceDescriptionIndex(response, resultKey);
        auto list = ResourceDescriptionIndex(*result.value, listKey);
        return list.value->as_array();
    }();
    for (auto& entry : entries) {
        if (!entry.is_object()) continue;
        auto object = resourceDescriptionObject(entry);
        object.erase(literal("description").view());
        entry = Json(object);
    }
    auto result = ResourceDescriptionIndex(response, resultKey);
    const auto assigned = Json(entries);
    // opIndexAssign accepts null or ordered receivers; it is not the strict ref getter.
    if (!result.value->is_object() && !result.value->is_null())
        throw core::settings::SettingsJsonError(
            literal("JSONValue must be object or null").retainedString(), literal("std/json.d").retainedString(), 829);
    Object object;
    if (result.value->is_object()) object = result.value->as_object();
    object[listKey] = assigned;
    *result.value = Json(object);
}
} // namespace

struct HttpTransport::Impl {
    static void* operator new(std::size_t bytes) {
        try { return ::operator new(bytes); }
        catch (const std::bad_alloc&) {
            throw nicxlive::core::d_runtime::ngStaticError<nicxlive::core::d_runtime::OutOfMemoryError>(
                std::source_location::current());
        }
    }
    static void operator delete(void* memory) noexcept { ::operator delete(memory); }
    struct AuthCode {
        String clientId, redirectUri, codeChallenge, scopeId, resource;
        Clock::time_point expiresAt;
    };
    struct AccessToken {
        String clientId, subject, scopeId, resource;
        Clock::time_point expiresAt;
        std::uint64_t grantId;
    };
    HttpTransport& owner;
    detail::HttpSessions sessions;
    MessageHandler messageHandler;
    std::shared_ptr<detail::SourceHTTPEventRuntime> runtime;
    detail::SourceHTTPListener listener;
    asio::io_context& loop() { return runtime->context(); }
    // SDK replies are synchronous. Bind the target to this request only, so
    // unrelated workers and UI notifications cannot consume its response.
    struct Reply { Impl* owner; Json* value; };
    inline static thread_local Reply reply{nullptr, nullptr};
    struct Subscriber {
        std::condition_variable_any changed;
        std::deque<std::shared_ptr<const std::string>> pending;
        bool closed = false;
    };
    std::mutex clientsMutex;
    std::vector<std::shared_ptr<Subscriber>> clients;
    std::mutex tokenMutex;
    String host;
    std::uint16_t port = 0;
    std::atomic_bool running{false}, shouldExit{false}, loopExited{false};
    std::atomic_bool auth{true};
    String issuer, canonicalResource;
    std::uint64_t nextGrantId = 0;
    StringMap<AccessToken> atDb;
    StringMap<AuthCode> codeDb;
    Form rtDb;
    Impl(HttpTransport& value, String address, std::uint16_t number)
        : owner(value), host(address), port(number) {
        issuer = selfBase() + "/auth"; canonicalResource = selfBase() + "/mcp";
    }
    std::string selfBase() const {
        const auto currentHost = host;
        const auto portText = std::to_string(port);
        std::string result;
        result.reserve(sizeof("http://") - 1 + currentHost.size() + 1 + portText.size());
        result.append("http://");
        result.append(currentHost.view());
        result.append(":");
        result.append(portText);
        return result;
    }
    std::string protectedResourceMetadataUrl() const {
        return selfBase() + "/.well-known/oauth-protected-resource/mcp";
    }
    void performStopListening() {
        attempt([&] {
            listener.stopListening();
        });
    }
    void deliver(Json message) {
        if (reply.owner == this && reply.value) {
            *reply.value = message;
            reply.value = nullptr;
        }
        std::lock_guard lock(clientsMutex);
        if (clients.empty()) return;
        auto event = std::make_shared<const std::string>("data: " + stringify(message) + "\n\n");
        for (const auto& client : clients) {
            // A stalled SSE reader must not hold up other requests or grow without bound.
            if (client->pending.size() >= 32) client->closed = true;
            else if (!client->closed) client->pending.push_back(event);
            client->changed.notify_one();
        }
    }
    void performShutdownOnEventLoop() {
        running.store(false);
        {
            std::lock_guard lock(clientsMutex);
            for (const auto& client : clients) client->changed.notify_one();
        }
        performStopListening();
        attempt([&] {
            runtime->exitEventLoop();
        });
    }
    std::optional<std::string> sessionPrincipal(const Connection& c) {
        if (!owner.authEnabled()) return std::string{};
        const auto value = header(c, "Authorization");
        if (!value.view().starts_with("Bearer ")) return std::nullopt;
        std::lock_guard lock(tokenMutex);
        const auto found = atDb.find(value.slice(7, value.size()));
        if (found == atDb.end()) return std::nullopt;
        const auto& token = found->second;
        if (Clock::now() >= token.expiresAt || !canonicalResource.view().starts_with(token.resource.view()))
            return std::nullopt;
        // A refresh renews the same grant. Independent approvals stay isolated,
        // even when two local clients use the same client ID and subject.
        return std::to_string(token.grantId);
    }
    void setUnauthorized(Connection& response) {
        response.status = 401;
        response.headers.set(http::field::www_authenticate,
            "Bearer resource_metadata=\"" + protectedResourceMetadataUrl() + "\"");
        response.headers.set(http::field::content_type, "application/json");
        response.writeBody(stringify(object({{"error", Json(literal("invalid_token"))}})));
    }
    std::optional<std::string> authorize(Connection& c) {
        auto principal = sessionPrincipal(c);
        if (!principal) setUnauthorized(c);
        return principal;
    }
    void handleDelete(Connection& c) {
        const auto principal = authorize(c);
        if (!principal) return;
        const auto id = sessionId(c);
        if (!id || !sessions.close(*id, *principal)) {
            c.status = 404;
            c.writeBody("");
            return;
        }
        RequestTask::current().retire();
        c.status = 204;
        c.writeHeader();
    }
    void handlePost(Connection& c) {
        const auto principal = authorize(c);
        if (!principal) return;
        auto body = readBodyUTF8(c);
        Json message;
        try {
            autorig::json::detail::FirstPassReader reader{body.retainedString()};
            // Source parseJSON uses default options, not strictParsing.
            message = reader.parseRoot();
        } catch (const core::settings::SettingsJsonError&) {
            c.headers.set(http::field::content_type, "application/json");
            c.writeBody(stringify(object({{"jsonrpc", Json(literal("2.0"))}, {"error",
                object({{"code", Json(-32700)}, {"message", Json(literal("Parse error"))}})}})));
            return;
        }
        const bool initializing = jsonStringEquals(&message, "method", "initialize");
        const bool listing = jsonStringEquals(&message, "method", "resources/list");
        const auto session = sessionId(c);
        if ((session || !initializing) &&
            !sessions.accept(c.routedSession, *principal)) {
            c.status = 404;
            c.writeBody("");
            return;
        }
        auto response = std::allocate_shared<Json>(nicxlive::core::d_runtime::SourceAllocator<Json>{});
        {
            if (RequestTask::current().stopToken().stop_requested()) throw detail::SourceTaskInterrupt();
            const auto previous = std::exchange(reply, Reply{this, response.get()});
            compat::ngRunWithScopeExit([&] { owner.handleMessage(message); }, [&] { reply = previous; });
        }
        c.headers.set(http::field::content_type, "application/json");
        const auto idKey = literal("id");
        const auto hasId = [&] {
            // JSONValue's `in` uses objectNoRef, including ordered conversion;
            // it is not the strict mutable-ref object getter.
            if (!message.is_object()) throw core::settings::SettingsJsonError(
                literal("JSONValue is not an object").retainedString(), literal("std/json.d").retainedString(), 337);
            auto object = message.as_object();
            if (object.isOrdered()) {
                Object converted;
                const auto pairs = object.orderedMembers();
                for (const auto pair : pairs) converted[pair.name] = pair.item;
                object = converted;
            }
            return object.if_contains(idKey.view()) != nullptr;
        }();
        // Keep the source's separate second lookup instead of reusing `in`'s
        // temporary AA cell or treating a non-object as a notification.
        if (!hasId || ResourceDescriptionIndex(message, idKey).value->is_null()) {
            c.status = 204; c.writeHeader();
        }
        else {
            if (jsonMember(response.get(), "result") && !jsonMember(response.get(), "error")) {
                if (initializing) {
                    const bool legacy = !session && legacyNjcInitialize(message) && legacyNjcRequest(c);
                    const auto id = sessions.open(*principal, legacy);
                    RequestTask::current().adoptSession(id);
                    c.headers.set("Mcp-Session-Id", id);
                } else if (listing) {
                    const auto resources = resource_listing::buildCurrentResourceList();
                    response->sourceIndexAssignSlot(literal("result")) = resources;
                }
            }
            stripResourceMetadataDescriptions(*response, message); c.writeBody(stringify(*response));
        }
    }
    void handleEvents(std::shared_ptr<Connection> c) {
        if (owner.authEnabled()) detail::httpLog("[MCP/HTTP] checking event authorization");
        if (!authorize(*c)) return;
        c->headers.set(http::field::content_type, "text/event-stream");
        c->headers.set(http::field::cache_control, "no-cache");
        c->headers.set(http::field::connection, "keep-alive");
        // Source acquires res.bodyWriter outside the prelude's catch(Exception).
        // A failed header write must not be swallowed or register a new client.
        c->startStream();
        const auto stream = c->bodyWriter();
        stream->writeEvent(":\n\n");
        const auto client = std::make_shared<Subscriber>();
        {
            std::lock_guard lock(clientsMutex);
            clients.push_back(client);
        }
        const auto stop = RequestTask::current().stopToken();
        compat::ngRunWithScopeExit([&] {
            for (;;) {
                std::shared_ptr<const std::string> event;
                {
                    std::unique_lock lock(clientsMutex);
                    client->changed.wait_for(lock, stop, std::chrono::seconds(10), [&] {
                        return !running.load() || client->closed || !client->pending.empty();
                    });
                    if (stop.stop_requested() || client->closed) break;
                    if (!running.load()) {
                        lock.unlock();
                        stream->writeEvent("event: shutdown\n\n");
                        break;
                    }
                    if (!client->pending.empty()) {
                        event = std::move(client->pending.front());
                        client->pending.pop_front();
                    }
                }
                stream->writeEvent(event ? *event : ": heartbeat\n\n");
            }
        }, [&] {
            std::lock_guard lock(clientsMutex);
            std::erase(clients, client);
        });
    }
    void handleProtectedResourceMetadata(Connection& c) {
        detail::httpLog("[MCP/HTTP] Protected Resource Metadata");
        c.headers.set(http::field::content_type, "application/json");
        c.writeBody(stringify(object({{"resource", Json(canonicalResource)},
            {"authorization_servers", Json(Array{Json(issuer)})}, {"bearer_methods_supported", strings({"header"})},
            {"scopes_supported", strings({"mcp:use"})}, {"resource_name", Json(literal("Local MCP Server"))}})));
    }
    void handleASMetadata(Connection& c) {
        detail::httpLog("[MCP/HTTP] AS Metadata");
        c.headers.set(http::field::content_type, "application/json");
        c.writeBody(stringify(object({{"issuer", Json(issuer)},
            {"authorization_endpoint", Json(std::string(issuer.view()) + "/authorize")},
            {"token_endpoint", Json(std::string(issuer.view()) + "/token")}, {"response_types_supported", strings({"code"})},
            {"grant_types_supported", strings({"authorization_code", "refresh_token"})},
            {"code_challenge_methods_supported", strings({"S256"})}, {"token_endpoint_auth_methods_supported", strings({"none"})},
            {"scopes_supported", strings({"mcp:use"})}})));
    }
    void handleAuthorize(Connection& c) {
        detail::httpLog("[MCP/HTTP] Authorization.");
        const auto query = c.url.query.isNull() ? Form{} : parseForm(c.url.query, true);
        auto client = get(query, "client_id", "mcp-local"), redirect = get(query, "redirect_uri");
        auto response = get(query, "response_type"), scope = get(query, "scope", "mcp:use");
        auto state = get(query, "state"), challenge = get(query, "code_challenge");
        auto method = get(query, "code_challenge_method", "S256"), resource = get(query, "resource");
        detail::httpLog("[MCP/HTTP] responseType=%s, redirectUri=%s resource=%s, canonicalResource=%s, chalMethod=%s",
            response, redirect, resource, canonicalResource, method);
        if (response.view() != "code" || redirect.empty() || !canonicalResource.view().starts_with(resource.view())
                || method.view() != "S256") {
            c.status = 400; c.writeBody("invalid_request"); return;
        }
        if (!redirect.view().starts_with("http://127.0.0.1") && !redirect.view().starts_with("http://localhost") &&
                !redirect.view().starts_with("https://")) {
            c.status = 400; c.writeBody("invalid_redirect_uri"); return;
        }
        auto decision = nijigenerate::api::mcp::auth::ngSimpleAuth({randToken(literal("req_")), client, scope,
            resource, state, redirect});
        if (decision.empty()) decision = literal("deny");
        const auto concatenate = [](std::initializer_list<String> parts) {
            std::size_t length = 0;
            for (const auto& part : parts) length += part.size();
            std::string joined(length, static_cast<char>(0xff));
            std::size_t offset = 0;
            for (const auto& part : parts) {
                if (!part.empty()) std::copy_n(part.data(), part.size(), joined.data() + offset);
                offset += part.size();
            }
            return String(std::move(joined));
        };
        String location;
        if (decision.view() == "approve") {
            auto code = randToken(literal("code_"));
            std::lock_guard lock(tokenMutex);
            codeDb[code] = {client, redirect, challenge, scope, resource, Clock::now() + std::chrono::hours(365 * 24)};
            location = concatenate({redirect, literal("?code="), code, literal("&state="), state});
        } else location = concatenate({redirect, literal("?error=access_denied&state="), state});
        c.status = 302; c.headers.set(http::field::location, std::string(location.view())); c.writeBody("");
    }
    void handleToken(Connection& c) {
        detail::httpLog("[MCP/HTTP] Token.");
        const auto body = readBodyUTF8(c);
        auto form = parseForm(body); auto grant = get(form, "grant_type");
        c.headers.set(http::field::content_type, "application/json");
        std::unique_lock tokenLock(tokenMutex);
        auto fail = [&]<std::size_t N>(const char (&body)[N]) {
            tokenLock.unlock();
            c.status = 400;
            c.writeBody(std::string(body, N - 1));
        };
        if (grant.view() == "authorization_code") {
            auto code = get(form, "code"), redirect = get(form, "redirect_uri"), client = get(form, "client_id", "mcp-local");
            auto verifier = get(form, "code_verifier"), resource = get(form, "resource");
            auto found = codeDb.find(code);
            if (found == codeDb.end()) { fail(R"({"error":"invalid_grant"})"); return; }
            auto ac = codeDb.at(code); codeDb.erase(code);
            if (Clock::now() > ac.expiresAt || ac.redirectUri != redirect || ac.clientId != client) {
                fail(R"({"error":"invalid_grant"})"); return;
            }
            if (sha256_b64url(verifier) != ac.codeChallenge) { fail(R"({"error":"invalid_grant"})"); return; }
            if (resource != ac.resource) { fail(R"({"error":"invalid_target"})"); return; }
            auto at = randToken(literal("at_")), rt = randToken(literal("rt_"));
            atDb[at] = {ac.clientId, literal("local-user"), ac.scopeId, ac.resource,
                Clock::now() + std::chrono::seconds(3600), ++nextGrantId};
            rtDb[rt] = at;
            tokenLock.unlock();
            const auto result = object({{"access_token", Json(at)}, {"token_type", Json(literal("Bearer"))},
                {"expires_in", Json(3600)}, {"refresh_token", Json(rt)}, {"scope", Json(ac.scopeId)}});
            c.status = 200; c.writeBody(stringify(result)); return;
        }
        if (grant.view() == "refresh_token") {
            auto rt = get(form, "refresh_token"), resource = get(form, "resource");
            auto found = rtDb.find(rt);
            if (found == rtDb.end()) { fail(R"({"error":"invalid_grant"})"); return; }
            const auto oldAt = rtDb.at(rt);
            auto existing = atDb.find(oldAt);
            if (existing == atDb.end()) { fail(R"({"error":"invalid_grant"})"); return; }
            auto old = atDb.at(oldAt);
            if (old.resource != resource) { fail(R"({"error":"invalid_target"})"); return; }
            auto at = randToken(literal("at_"));
            old.expiresAt = Clock::now() + std::chrono::seconds(3600);
            atDb[at] = old;
            rtDb[rt] = at;
            tokenLock.unlock();
            const auto result = object({{"access_token", Json(at)}, {"token_type", Json(literal("Bearer"))},
                {"expires_in", Json(3600)}, {"refresh_token", Json(rt)}, {"scope", Json(old.scopeId)}});
            c.status = 200; c.writeBody(stringify(result)); return;
        }
        fail(R"({"error":"unsupported_grant_type"})");
    }
    void dispatch(std::shared_ptr<Connection> c) {
        const auto path = c->url.path.view();
        const auto method = c->request.method;
        using Route = detail::SourceLiteralRoute;
        if (detail::sourceHTTPRouteMatches(Route::mcp, method, path)) handlePost(*c);
        else if (detail::sourceHTTPRouteMatches(Route::mcpDelete, method, path)) handleDelete(*c);
        else if (detail::sourceHTTPRouteMatches(Route::mcpGet, method, path)) {
            c->status = 405;
            c->headers.set(http::field::allow, "POST, DELETE");
            c->writeBody("");
        }
        else if (detail::sourceHTTPRouteMatches(Route::events, method, path)) handleEvents(c);
        else if (detail::sourceHTTPRouteMatches(Route::protectedResourceMetadata, method, path)) handleProtectedResourceMetadata(*c);
        else if (detail::sourceHTTPRouteMatches(Route::authorizationServerMetadata, method, path)) handleASMetadata(*c);
        else if (detail::sourceHTTPRouteMatches(Route::authorize, method, path)) {
            // The handler logs its entry before evaluating the lazy query.
            handleAuthorize(*c);
        }
        else if (detail::sourceHTTPRouteMatches(Route::token, method, path)) handleToken(*c);
        else {
            compat::RetainedString debugMessage;
            httpSourceLog(SourceLogLevel::diagnostic, "No response written for %s",
                [&] { return std::tuple(c->request.requestURI); });
#ifndef NDEBUG
            debugMessage = detail::sourceHTTPNotFoundDebug(c->request.requestURI.retainedString());
#endif
            writeDefaultError(*c, 404, std::nullopt, std::move(debugMessage));
        }
    }
    // A peer owns the wire, never a thread. Only complete requests enter a
    // session FIFO. Idle sockets and partial uploads cannot block other peers.
    struct Peer : std::enable_shared_from_this<Peer> {
        Impl& transport;
        std::weak_ptr<detail::SourceHTTPServerContext> server;
        Tcp::socket socket;
        asio::steady_timer deadline;
        std::string input;
        bool closed = false;

        Peer(Impl& owner, Tcp::socket value, std::shared_ptr<detail::SourceHTTPServerContext> context)
            : transport(owner), server(context), socket(std::move(value)), deadline(socket.get_executor()) {
            Error ignored;
            socket.set_option(Tcp::no_delay(true), ignored);
        }
        void close() noexcept {
            closed = true;
            Error ignored;
            socket.close(ignored);
            try { deadline.cancel(); } catch (...) {}
        }
        void armTimeout() {
            deadline.expires_after(std::chrono::seconds(10));
            deadline.async_wait([weak = weak_from_this()](Error error) {
                if (error) return;
                if (auto peer = weak.lock()) peer->close();
            });
        }
        void next() {
            asio::co_spawn(socket.get_executor(), receive(),
                [self = shared_from_this()](std::exception_ptr error) {
                    if (error) self->close();
                });
        }
        asio::awaitable<void> readBytes(std::size_t size) {
            if (size > input.size()) {
                co_await asio::async_read(socket, asio::dynamic_buffer(input),
                    asio::transfer_exactly(size - input.size()), asio::use_awaitable);
            }
        }
        asio::awaitable<void> readBody(Connection& c) {
            if (detail::request_header_source::equalName(c.request.headers.get("Expect").view(), "100-continue")) {
                constexpr std::string_view interim = "HTTP/1.1 100 Continue\r\n\r\n";
                co_await asio::async_write(socket, asio::buffer(interim), asio::use_awaitable);
            }
            if (!c.chunked) {
                co_await readBytes(c.contentLength);
                c.body.assign(input, 0, c.contentLength);
                input.erase(0, c.contentLength);
                co_return;
            }
            for (;;) {
                const auto end = co_await asio::async_read_until(socket,
                    asio::dynamic_buffer(input, 16384), "\r\n", asio::use_awaitable);
                const auto count = detail::requestChunkLength(std::string_view(input).substr(0, end - 2));
                if (count > 2097152 - c.body.size())
                    throw detail::HTTPStatusException(413,
                        compat::RetainedString::fromStaticLiteral("Request Entity Too Large"), 1838);
                input.erase(0, end);
                const auto size = static_cast<std::size_t>(count);
                co_await readBytes(size + 2);
                if (input.compare(size, 2, "\r\n") != 0) throw std::runtime_error("Bad chunk footer");
                c.body.append(input, 0, size);
                input.erase(0, size + 2);
                if (!size) co_return;
            }
        }
        asio::awaitable<void> receive() {
            armTimeout();
            auto c = std::make_shared<Connection>();
            try {
                const auto end = co_await asio::async_read_until(socket,
                    asio::dynamic_buffer(input, 16384), "\r\n\r\n", asio::use_awaitable);
                c->read(std::string_view(input).substr(0, end), detail::SourceAuthClock::now());
                input.erase(0, end);
                co_await readBody(*c);
                deadline.cancel();
                const auto context = server.lock();
                if (!context || closed) co_return;
                auto handler = context->selectRequestHandler(c->request.headers.get("Host").view(),
                    context->defaultRequestHandler());
                if (!handler) co_return;
                c->streamWrite = [weak = weak_from_this()](std::string bytes) {
                    if (auto peer = weak.lock()) peer->sendStream(std::move(bytes));
                    else throw detail::SourceTaskInterrupt();
                };
                using Route = detail::SourceLiteralRoute;
                if (detail::sourceHTTPRouteMatches(Route::mcp, c->request.method, c->url.path.view()) ||
                    detail::sourceHTTPRouteMatches(Route::mcpDelete, c->request.method, c->url.path.view())) {
                    const auto id = sessionId(*c);
                    if (const auto principal = transport.sessionPrincipal(*c))
                        c->routedSession = transport.sessions.resolve(id.value_or(""), *principal,
                            !id && legacyNjcRequest(*c));
                }
                auto job = [self = shared_from_this(), c, handler] {
                    self->process(c, handler);
                };
                if (transport.runtime->scheduler().submit(c->routedSession, std::move(job))) co_return;
                writeDefaultError(*c, 503);
            } catch (const boost::system::system_error& error) {
                if (error.code() != asio::error::not_found) co_return;
                writeDefaultError(*c, 400);
            } catch (const detail::HTTPStatusException& error) {
                writeDefaultError(*c, static_cast<unsigned>(error.status()), error.msg,
                    error.debugMessage.retainedString());
            } catch (const std::exception& error) {
                writeDefaultError(*c, 400, std::nullopt, exceptionDebug(error));
            } catch (...) {
                writeDefaultError(*c, 500);
            }
            send(std::move(c->output), false);
        }
        void process(const std::shared_ptr<Connection>& c, const detail::SourceHTTPRequestHandler& handler) {
            bool keep = c->persistent();
            try {
                handler(c);
                if (c->streaming) c->finishStream();
            } catch (const detail::SourceTaskInterrupt&) {
                keep = false;
            } catch (const detail::HTTPStatusException& error) {
                keep = false;
                if (!c->responseStarted) writeDefaultError(*c, static_cast<unsigned>(error.status()),
                    error.msg, error.debugMessage.retainedString());
            } catch (const std::exception& error) {
                keep = false;
                if (!c->responseStarted) writeDefaultError(*c, 500, std::nullopt, exceptionDebug(error));
            } catch (...) {
                keep = false;
                if (!c->responseStarted) writeDefaultError(*c, 500);
            }
            asio::post(transport.loop(), [self = shared_from_this(), bytes = std::move(c->output), keep]() mutable {
                self->send(std::move(bytes), keep);
            });
        }
        void send(std::string bytes, bool keep) {
            if (closed) return;
            armTimeout();
            auto data = std::make_shared<std::string>(std::move(bytes));
            asio::async_write(socket, asio::buffer(*data),
                [self = shared_from_this(), data, keep](Error error, std::size_t) {
                    if (error || !keep || self->closed) self->close();
                    else self->next();
                });
        }
        // SSE is a separate, long-lived subscription. Apply backpressure on
        // its producer, never on the listener or an MCP session worker.
        void sendStream(std::string bytes) {
            struct Completion {
                std::mutex mutex;
                std::condition_variable_any ready;
                bool done = false;
                Error error;
                void complete(Error result) {
                    const std::lock_guard lock(mutex);
                    error = result;
                    done = true;
                    ready.notify_one();
                }
            };
            auto state = std::make_shared<Completion>();
            auto data = std::make_shared<std::string>(std::move(bytes));
            asio::post(transport.loop(), [self = shared_from_this(), state, data] {
                if (self->closed) return state->complete(asio::error::operation_aborted);
                self->armTimeout();
                asio::async_write(self->socket, asio::buffer(*data),
                    [self, state, data](Error error, std::size_t) {
                        self->deadline.cancel();
                        state->complete(error);
                    });
            });
            std::unique_lock lock(state->mutex);
            if (!state->ready.wait(lock, RequestTask::current().stopToken(), [&] { return state->done; }))
                throw detail::SourceTaskInterrupt();
            if (state->error) throw boost::system::system_error(state->error);
        }
    };
    std::vector<std::weak_ptr<Peer>> peers;
    void accept(Tcp::socket socket, std::shared_ptr<detail::SourceHTTPServerContext> server) {
        std::erase_if(peers, [](const auto& peer) { return peer.expired(); });
        if (peers.size() >= 64) return;
        auto peer = std::make_shared<Peer>(*this, std::move(socket), std::move(server));
        peers.push_back(peer);
        peer->next();
    }
    void shutdownTick(const std::shared_ptr<asio::steady_timer>& timer) {
        timer->expires_after(std::chrono::milliseconds(100));
        timer->async_wait(runtime->scheduler().trackNativeCompletion(
            [this, timer, lifetime = owner.weak_from_this()](Error error) {
                const auto keepAlive = lifetime.lock();
                if (error || !keepAlive) return;
                runtime->scheduler().reap();
                if (shouldExit.load()) performShutdownOnEventLoop();
                else shutdownTick(timer);
            }));
    }
};

HttpTransport::HttpTransport(String host, std::uint16_t port) : impl_(std::make_unique<Impl>(*this, host, port)) {}
HttpTransport::~HttpTransport() = default;
// Object defaults, Digital Mars 2000-2011, BSL-1.0;
// complete notice: nicxlive/core/licenses/druntime-associative-array.txt.
void HttpTransport::prepareSourceClassInfo() { prepareHttpClassInfo(); }
compat::RetainedString HttpTransport::toString() {
    const auto keepAlive = weak_from_this().lock();
    prepareSourceClassInfo();
    return nicxlive::core::d_runtime::ngObjectClassName(typeid(*this));
}
std::size_t HttpTransport::toHash() noexcept {
    const auto address = reinterpret_cast<std::size_t>(dynamic_cast<const void*>(this));
    return address ^ (address >> 4);
}
bool HttpTransport::opEquals(std::shared_ptr<HttpTransport> other) {
    return other && dynamic_cast<const void*>(this) == dynamic_cast<const void*>(other.get());
}
int HttpTransport::opCmp(std::shared_ptr<HttpTransport>) {
    const auto keepAlive = weak_from_this().lock();
    prepareSourceClassInfo();
    const auto className = nicxlive::core::d_runtime::ngObjectClassName(typeid(*this));
    const auto message = comparisonMessage(className);
    throw compat::ThrowableException(message,
        compat::RetainedString::fromStaticLiteral("object.d"), 195);
}
bool ngHttpTransportObjectEquals(std::shared_ptr<HttpTransport> left, std::shared_ptr<HttpTransport> right) {
    return nicxlive::core::common::ngClassObjectEquals(std::move(left), std::move(right), &prepareHttpClassInfo);
}
bool HttpTransport::authEnabled() { return impl_->auth; }
void HttpTransport::authEnabled(bool value) { impl_->auth = value; }
void HttpTransport::setMessageHandler(MessageHandler handler) {
    const auto keepAlive = shared_from_this();
    impl_->messageHandler = std::move(handler);
}
void HttpTransport::handleMessage(JsonValue message) {
    const auto keepAlive = shared_from_this();
    if (impl_->messageHandler) impl_->messageHandler(message);
}
void HttpTransport::sendMessage(JsonValue message) {
    const auto keepAlive = shared_from_this();
    impl_->deliver(message);
}
void HttpTransport::run() {
    const auto keepAlive = shared_from_this();
    impl_->sessions.clear();
    const auto cleanup = [&] {
        impl_->running.store(false);
        compat::ngRunWithScopeExit([&] { impl_->performStopListening(); }, [&] {
            for (auto& weak : impl_->peers) if (auto peer = weak.lock()) peer->close();
            impl_->peers.clear();
            if (impl_->runtime) impl_->runtime->scheduler().shutdown();
            impl_->sessions.clear();
            impl_->loopExited.store(true);
        });
    };
    compat::ngRunWithScopeExit([&] {
        detail::httpLog("[MCP/HTTP] run(): binding on %s:%s", impl_->host, impl_->port);
        impl_->runtime = detail::SourceHTTPEventRuntime::current();
        impl_->listener = impl_->runtime->listen(impl_->host.retainedString(), impl_->port,
            [receiver = this, lifetime = keepAlive](std::shared_ptr<Connection> connection) {
                (void)lifetime;
                receiver->impl_->dispatch(std::move(connection));
            }, [receiver = impl_.get()](Tcp::socket socket, auto context) {
                receiver->accept(std::move(socket), std::move(context));
            },
            [](detail::SourceHTTPListenEvent event, std::string_view host, std::uint16_t port) {
                if (event == detail::SourceHTTPListenEvent::listening) {
                    if (host.find(':') != std::string_view::npos) {
                        std::string urlHost;
                        urlHost.reserve(host.size() + 2);
                        urlHost += '['; urlHost += host; urlHost += ']';
                        httpSourceLog(SourceLogLevel::info, "Listening for requests on http://%s:%s/",
                            [&] { return std::tuple(String(std::move(urlHost)), port); });
                    } else httpSourceLog(SourceLogLevel::info, "Listening for requests on http://%s:%s/",
                        [&] { return std::tuple(host, port); });
                } else if (event == detail::SourceHTTPListenEvent::stopped)
                    httpSourceLog(SourceLogLevel::info, "Stopped to listen for HTTP requests on %s:%s",
                        [&] { return std::tuple(host, port); });
                else httpSourceLog(SourceLogLevel::warn, "Failed to listen on %s:%s",
                    [&] { return std::tuple(host, port); });
            });
        impl_->running.store(true);
        // Close can race startup, before the event loop has even been entered.
        if (impl_->shouldExit.load()) return;
        const auto shutdownTimer = std::make_shared<asio::steady_timer>(impl_->loop());
        impl_->shutdownTick(shutdownTimer);
        compat::ngRunWithScopeExit([&] {
            detail::httpLog("[MCP/HTTP] run(): listening on %s:%s", impl_->host, impl_->port);
            impl_->runtime->runEventLoop();
            detail::httpLog("[MCP/HTTP] run(): event loop exited");
        }, [&] { shutdownTimer->cancel(); });
    }, cleanup);
}
void HttpTransport::close() {
    const auto keepAlive = shared_from_this();
    impl_->shouldExit.store(true);
    impl_->running.store(false);
    detail::httpLog("[MCP/HTTP] close(): request transport shutdown");
}
bool HttpTransport::hasExited() const noexcept { return impl_->loopExited.load(); }
std::shared_ptr<HttpTransport> createHttpTransport(String host, std::uint16_t port) {
    return std::allocate_shared<HttpTransport>(
        nicxlive::core::d_runtime::SourceAllocator<HttpTransport>{}, host, port);
}
ExtMCPServer::ExtMCPServer(std::shared_ptr<Transport> transport, String name, String version)
    : detail::ExtMCPServerTransport(transport), MCPServer(transport, name, version) {}
void ExtMCPServer::prepareSourceClassInfo() { prepareHttpClassInfo(); }
compat::RetainedString ExtMCPServer::toString() {
    const auto keepAlive = weak_from_this().lock();
    prepareSourceClassInfo();
    return nicxlive::core::d_runtime::ngObjectClassName(typeid(*this));
}
std::size_t ExtMCPServer::toHash() noexcept {
    const auto address = reinterpret_cast<std::size_t>(dynamic_cast<const void*>(this));
    return address ^ (address >> 4);
}
bool ExtMCPServer::opEquals(std::shared_ptr<ExtMCPServer> other) {
    return other && dynamic_cast<const void*>(this) == dynamic_cast<const void*>(other.get());
}
int ExtMCPServer::opCmp(std::shared_ptr<ExtMCPServer>) {
    const auto keepAlive = weak_from_this().lock();
    prepareSourceClassInfo();
    const auto className = nicxlive::core::d_runtime::ngObjectClassName(typeid(*this));
    const auto message = comparisonMessage(className);
    throw compat::ThrowableException(message,
        compat::RetainedString::fromStaticLiteral("object.d"), 195);
}
bool ngExtMCPServerObjectEquals(std::shared_ptr<ExtMCPServer> left, std::shared_ptr<ExtMCPServer> right) {
    return nicxlive::core::common::ngClassObjectEquals(std::move(left), std::move(right), &prepareHttpClassInfo);
}
void ExtMCPServer::stop() {
    const auto keepAlive = shared_from_this();
    const auto receiver = _transport;
    if (receiver) receiver->close();
}
bool ExtMCPServer::transportExited() const {
    const auto keepAlive = shared_from_this();
    auto http = std::dynamic_pointer_cast<HttpTransport>(_transport);
    return !http || http->hasExited();
}
} // namespace nijigenerate::api::mcp::http_transport
