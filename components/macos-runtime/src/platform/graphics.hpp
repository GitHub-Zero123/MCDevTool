#pragma once

#include <cstdint>
#include <functional>
#include <vector>

#include "../symbols.hpp" // eglSymbols、glesSymbols

namespace runtime {
    // 一帧画面，RGBA，最下面一行在前。
    struct Frame {
        int                       width  = 0;
        int                       height = 0;
        std::vector<std::uint8_t> pixels;
    };

    // 引擎每画完一帧、画面交给系统之前，在渲染线程上调用。引擎开始画之前设好。
    void onFrame(std::function<void()> callback);
    // 只在 onFrame 的回调里用。
    Frame readFrame();
    // 引擎到现在画了多少帧。任何线程。
    [[nodiscard]] unsigned long long framesDrawn();
} // namespace runtime
