#pragma once
#include <nijigenerate/compat/retained_string.hpp>
#include <array>
#include <memory>
#include <string_view>

namespace nijigenerate::autorig {
// Only the worker owns the model between synchronous editor handoffs.
inline thread_local bool rigWorker = false;
inline thread_local bool workerModelActive = false;
// These are accessed only on the UI thread. No live model handles escape.
inline thread_local bool modelOnWorker = false;
inline thread_local std::array<float, 4> rigViewBounds{};
void ngFinishRigEdit();
}
namespace nijigenerate::core::actionstack { void ngInitRigActionStack(); }
namespace nijigenerate::project {
class Project;
void ngAttachRigProject(std::shared_ptr<Project> project);
void ngRecordRigEdit(compat::RetainedString before, compat::RetainedString after);
void ngRestoreRigJson(std::string_view json);
}
