#pragma once

#include <chrono>
#include <functional>

namespace runtime {
    // 任何线程：让主线程在它的事件循环里运行 task，按交来的顺序，delay 之后。不等结果。
    void onMainThread(std::function<void()> task, std::chrono::milliseconds delay = {});
} // namespace runtime
