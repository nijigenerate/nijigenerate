#include "native_signature.hpp"
#include <serde_json.hpp>
#include <algorithm>
#include <bit>
#include <cstring>
#include <stdexcept>
#include <string>

namespace nijigenerate::autorig::deterministic::native_detail {
namespace {
// Preserve array order, but not the iteration order of maps. The binary stream
// has explicit value tags, byte lengths for strings and fixed-width numbers.
// Never copy a native object representation containing padding or pointers.
class AuthoredStateSink final : public nicxlive::core::serde::TypedValueSink {
    struct Field {
        std::string name;
        std::size_t start, value, end;
    };
    struct Object {
        std::vector<Field> fields;
        bool node;
    };
    std::vector<Object> objects;
    std::vector<std::uint8_t> bytes, scratch;

    template<class T> void number(T value) {
        const auto pos = bytes.size();
        bytes.resize(pos + sizeof(T));
        if constexpr (std::endian::native == std::endian::little)
            std::memcpy(bytes.data() + pos, &value, sizeof(T));
        else
            for (unsigned i = 0; i < sizeof(T); ++i)
                bytes[pos + i] = static_cast<std::uint8_t>(value >> (8 * i));
    }

    void text(std::string_view value) {
        number(static_cast<std::uint64_t>(value.size()));
        if (!value.empty()) bytes.insert(bytes.end(), value.begin(), value.end());
    }

    bool isNode() const {
        if (objects.empty() || objects.back().fields.empty()) return false;
        const auto& parent = objects.back();
        const auto& key = parent.fields.back().name;
        return (objects.size() == 1 && key == "nodes") || (parent.node && key == "children");
    }

    void finishObject() {
        auto& object = objects.back();
        auto& fields = object.fields;
        if (fields.empty()) return;
        fields.back().end = bytes.size();
        const auto start = fields.front().start;
        // The serialization order may put the flag after the generated mesh.
        const bool resized = object.node && std::ranges::any_of(fields, [&](const Field& f) {
            return f.name == "auto_resized" && f.end == f.value + 1 &&
                bytes[f.value] == static_cast<std::uint8_t>(Token::True);
        });
        if (!resized && std::ranges::is_sorted(fields, {}, &Field::name)) return;
        std::stable_sort(fields.begin(), fields.end(), [](const Field& a, const Field& b) {
            return a.name < b.name;
        });
        scratch.clear();
        scratch.reserve(bytes.size() - start);
        for (const auto& f : fields) {
            if (resized && f.name == "mesh") continue;
            scratch.insert(scratch.end(), bytes.begin() + f.start, bytes.begin() + f.end);
        }
        bytes.resize(start);
        bytes.insert(bytes.end(), scratch.begin(), scratch.end());
    }

public:
    void put(Token token, std::uint64_t bits, std::string_view value) override {
        const auto pos = bytes.size();
        if (token == Token::EndObject) {
            finishObject();
            objects.pop_back();
        }
        bytes.push_back(static_cast<std::uint8_t>(token));
        switch (token) {
        case Token::Object:
            objects.push_back({{}, isNode()});
            break;
        case Token::Key:
        case Token::EscapedKey: {
            auto& fields = objects.back().fields;
            if (!fields.empty()) fields.back().end = pos;
            text(value);
            fields.push_back({std::string(value), pos, bytes.size(), 0});
            break;
        }
        case Token::String: text(value); break;
        case Token::Float: number(static_cast<std::uint32_t>(bits)); break;
        case Token::Signed:
        case Token::Unsigned:
        case Token::Double: number(bits); break;
        default: break;
        }
    }

    std::vector<std::uint8_t> finish() && {
        if (!objects.empty()) throw std::logic_error("Unclosed model object");
        return std::move(bytes);
    }
};
}

std::vector<std::uint8_t> captureAuthoredState(const WriteModel& serialize) {
    AuthoredStateSink sink;
    nicxlive::core::serde::TypedJsonWriter writer(sink);
    serialize(writer);
    return std::move(sink).finish();
}

void writeCheckpoint(const WriteModel& serialize, std::vector<std::uint8_t>* signature) {
    using Writer = nicxlive::core::serde::TypedJsonWriter;
    if (!signature) {
        Writer writer;
        serialize(writer);
        return;
    }
    AuthoredStateSink sink;
    Writer writer(sink, Writer::Output::ValuesAndJson);
    serialize(writer);
    *signature = std::move(sink).finish();
}
} // namespace nijigenerate::autorig::deterministic::native_detail
