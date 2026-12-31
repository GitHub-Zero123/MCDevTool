#pragma once

#include <cstddef>
#include <span>

#include "window.hpp"

namespace runtime {
    // 给新窗口找个位置，让屏幕上的每个游戏窗口都尽量露出来。先占四角，再往中间放。
    // 大小都是外框的。others 是别的游戏窗口，由前到后，前 front 个挡在新窗口前面。
    Placement::Area
    arrange(Placement::Area screen, int width, int height, std::span<const Placement::Area> others, std::size_t front);
} // namespace runtime
