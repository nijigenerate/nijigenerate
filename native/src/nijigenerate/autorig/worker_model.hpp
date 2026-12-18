#pragma once
#include <memory>

namespace nicxlive::core { class Puppet; }
namespace nijigenerate::autorig {
// Only a private, thread-local project can grant worker-side editing.
inline thread_local bool rigWorker = false;
inline thread_local bool workerModelActive = false;
void ngPublishRigModel();
}
namespace nijigenerate::core::actionstack { void ngInitRigActionStack(); }
namespace nijigenerate::project {
void ngAttachRigProject(std::shared_ptr<nicxlive::core::Puppet> puppet);
void ngPublishRigPuppet(std::shared_ptr<nicxlive::core::Puppet> expected,
    std::shared_ptr<nicxlive::core::Puppet> puppet);
}
