#pragma once

#include <atomic>

// 引擎手里的“安卓窗口”。platform/window 创建并维护它，EGL 用 layer 建表面，ANativeWindow_* 函数读大小。
struct ANativeWindow {
    void*            layer = nullptr; // CAMetalLayer*
    std::atomic<int> width{0};        // 画面大小，像素，窗口改变时更新
    std::atomic<int> height{0};
};
