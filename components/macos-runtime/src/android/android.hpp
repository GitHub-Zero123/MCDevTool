#pragma once

#include <functional>

#include "../symbols.hpp"

namespace runtime {
    // 引擎自己导出、但要换成我们的函数，交给 Loader::interpose。
    Symbols androidInterposers();

    // 主线程相当于安卓的界面线程：它的 ALooper 不自己等待，登记在上面的描述符由系统的主队列通知。
    void prepareMainLooper();
    // 在主线程上运行 task 并等它结束；已经在主线程上时直接运行。
    void runOnMainThread(const std::function<void()>& task);
} // namespace runtime
