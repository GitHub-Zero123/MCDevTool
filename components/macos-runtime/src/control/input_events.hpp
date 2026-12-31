#pragma once

#include <optional>
#include <string>
#include <vector>

#include "../platform/input.hpp"
#include "server.hpp"

namespace runtime {
    // input 的 send 里的一个事件。
    struct InputEvent {
        enum class Kind { Move, Button, Look, Wheel, Key, Text, Touch, Wait };

        Kind                     kind       = Kind::Wait;
        bool                     positioned = false; // 给了 x 和 y
        double                   x = 0, y = 0, dx = 0, dy = 0;
        int                      code = 0; // 鼠标键、键码、手指编号或者毫秒数
        bool                     down = false;
        std::optional<int>       mods;
        Input::TouchPhase        phase = Input::TouchPhase::Start;
        std::vector<std::string> text; // 换行和退格各自单独成段，其余连在一起
    };

    // 写错时抛 InvalidRequest，带上是第几个事件。
    std::vector<InputEvent> parseInputEvents(const Json& events);
} // namespace runtime
