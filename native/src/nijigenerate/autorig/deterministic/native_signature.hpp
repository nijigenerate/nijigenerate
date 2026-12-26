#pragma once
#include <cstdint>
#include <functional>
#include <vector>

namespace nicxlive::core::serde { class TypedJsonWriter; }
namespace nijigenerate::autorig::deterministic::native_detail {

using WriteModel = std::function<void(nicxlive::core::serde::TypedJsonWriter&)>;

// Process-local change detection only. Project files keep their INX encoding.
std::vector<std::uint8_t> captureAuthoredState(const WriteModel& serialize);
void writeCheckpoint(const WriteModel& serialize, std::vector<std::uint8_t>* signature);

} // namespace nijigenerate::autorig::deterministic::native_detail
