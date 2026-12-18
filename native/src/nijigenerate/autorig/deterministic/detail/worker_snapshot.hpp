#pragma once
#include "../native_stage.hpp"

namespace nijigenerate::autorig::deterministic::native_detail {
void beginRigModel(Task task, compat::RetainedString json);
void commitRigStage(compat::RetainedString json);
void restoreRigModel(compat::ConstSlice<std::uint8_t> model);
compat::Slice<std::uint8_t> rigSnapshot(Task task, compat::RetainedString* signature = nullptr);
}
