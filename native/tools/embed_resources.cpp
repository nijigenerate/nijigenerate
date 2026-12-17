#include "../src/nijigenerate/autorig/deterministic/detail/sha256.hpp"

#include <charconv>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>

namespace fs = std::filesystem;
using nijigenerate::autorig::deterministic::contracts::detail::Sha256;

namespace {
constexpr char hex[] = "0123456789abcdef";

fs::path utf8Path(std::string_view bytes) {
    return fs::path(std::u8string(bytes.begin(), bytes.end()));
}

std::string readFile(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("Cannot read " + path.string());
    return {std::istreambuf_iterator<char>(input), {}};
}

void writeChanged(const fs::path& path, std::string_view content) {
    if (fs::exists(path) && readFile(path) == content) return;
    fs::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary);
    output.write(content.data(), static_cast<std::streamsize>(content.size()));
    output.close();
    if (!output) throw std::runtime_error("Cannot write " + path.string());
}

std::string digest(std::string_view value) {
    Sha256 hash;
    hash.put({reinterpret_cast<const std::uint8_t*>(value.data()), value.size()});
    std::string result;
    for (const auto byte : hash.finish()) {
        result += hex[byte >> 4];
        result += hex[byte & 15];
    }
    return result;
}

std::string quoted(std::string_view value, bool json) {
    std::string result = "\"";
    for (const unsigned char byte : value) {
        if (byte == '"' || byte == '\\') {
            result += '\\';
            result += static_cast<char>(byte);
        } else if (json && byte < 32) {
            result += "\\u00";
            result += hex[byte >> 4];
            result += hex[byte & 15];
        } else if (!json && (byte < 32 || byte >= 127)) {
            result += '\\';
            result += static_cast<char>('0' + (byte >> 6));
            result += static_cast<char>('0' + ((byte >> 3) & 7));
            result += static_cast<char>('0' + (byte & 7));
        } else {
            result += static_cast<char>(byte);
        }
    }
    return result + '"';
}

std::string byteSource(std::string_view symbol, std::string_view bytes) {
    std::string result = "#include <cstdint>\nnamespace nijigenerate::resources::detail {\n"
        "extern const std::uint8_t ";
    result += symbol;
    result += "[] = {\n";
    result.reserve(result.size() + 4 * bytes.size() + bytes.size() / 32 + 12);
    if (bytes.empty()) result += "0";
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        char digits[3];
        const auto number = std::to_chars(digits, digits + sizeof(digits),
            static_cast<unsigned char>(bytes[i]));
        result.append(digits, number.ptr);
        result += ',';
        if ((i + 1) % 32 == 0 && i + 1 < bytes.size()) result += '\n';
    }
    return result + "\n};\n}\n";
}

constexpr char header[] = R"(#pragma once
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
namespace nijigenerate::resources {
struct EmbeddedResource { std::string_view name; std::span<const std::uint8_t> bytes; };
std::span<const EmbeddedResource> ngEmbeddedResources();
std::optional<std::span<const std::uint8_t>> ngEmbeddedResource(std::string_view name);
}
)";
}

int main(int argc, char** argv) {
    if (argc != 3) {
        std::cerr << "Usage: nijigenerate_embed_resources ROOT OUTPUT_DIRECTORY\n";
        return 2;
    }
    try {
        const fs::path root = utf8Path(argv[1]);
        const fs::path output = utf8Path(argv[2]);
        std::ifstream inputs(output / "inputs.txt");
        if (!inputs) throw std::runtime_error("Cannot read resource inventory");
        std::string declarations, inventory, manifest = "[";
        std::string input;
        std::size_t resourceCount = 0;
        while (std::getline(inputs, input)) {
            if (input.empty()) continue;
            const auto path = utf8Path(input);
            const auto relative = path.lexically_relative(root).generic_u8string();
            const std::string name(relative.begin(), relative.end());
            const auto symbol = "resource_" + digest(name);
            const auto bytes = readFile(path);
            const auto size = std::to_string(bytes.size());
            writeChanged(output / (symbol + ".cpp"), byteSource(symbol, bytes));
            declarations += "extern const std::uint8_t " + symbol + "[];\n";
            if (resourceCount++ != 0) {
                inventory += ",\n";
                manifest += ',';
            }
            inventory += "    {" + quoted(name, false) + ", {detail::" + symbol + ", " + size + "}}";
            manifest += "\n  {\n    \"name\": " + quoted(name, true) + ",\n    \"size\": " + size
                + ",\n    \"sha256\": \"" + digest(bytes) + "\"\n  }";
        }
        if (!inputs.eof()) throw std::runtime_error("Cannot finish reading resource inventory");
        writeChanged(output / "manifest.json", manifest + (resourceCount == 0 ? "]\n" : "\n]\n"));
        writeChanged(output / "include/nijigenerate/resources/embedded.hpp", header);
        writeChanged(output / "embedded.cpp", "#include \"nijigenerate/resources/embedded.hpp\"\n"
            "#include <array>\nnamespace nijigenerate::resources {\nnamespace detail {\n" + declarations +
            "}\nstatic const std::array<EmbeddedResource, " + std::to_string(resourceCount) +
            "> inventory{{\n" + inventory + R"(
}};
std::span<const EmbeddedResource> ngEmbeddedResources() { return inventory; }
std::optional<std::span<const std::uint8_t>> ngEmbeddedResource(std::string_view name) {
    for (const auto& entry : inventory) if (entry.name == name) return entry.bytes;
    return std::nullopt;
}
}
)");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
