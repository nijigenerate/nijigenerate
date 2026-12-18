#include "contracts.hpp"
#include <nijigenerate/autorig/framework.hpp>
#include <nijigenerate/core/processing_checkpoint.hpp>

namespace nijigenerate::autorig::deterministic::contracts {
void ngRigCheckpoint(std::shared_ptr<framework::AutoRigTaskContext> context) {
    if (context && context->isCanceled()) throw core::processing::Canceled{};
}
}
