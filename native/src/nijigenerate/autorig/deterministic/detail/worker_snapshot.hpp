#pragma once
#include "../native_stage.hpp"

namespace nijigenerate::autorig::deterministic::native_detail {
void beginRigModel(Task task);
void commitRigStage();
void restoreRigModel(compat::ConstSlice<std::uint8_t> model);
compat::Slice<std::uint8_t> rigSnapshot(Task task, std::vector<std::uint8_t>* signature = nullptr);
}
