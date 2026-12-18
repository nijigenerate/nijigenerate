#pragma once
#include <mutex>

namespace nijigenerate::backend::vulkan {
// The editor and compute jobs use the same VkQueue. Fence waits, pipeline
// creation and all command recording are independent of this lock.
inline std::mutex queueMutex;
}
