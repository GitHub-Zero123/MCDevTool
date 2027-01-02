#pragma once

#include <functional>
#include <optional>

#include "commands.hpp"

namespace runtime {
    // 本进程是否开着 dataDirectory 里的某个存档（它的 db/ 下有打开的文件）。
    bool worldOpen();

    // 结束游戏：开着存档时让引擎自己保存并关掉它，在别人的存档里做客时先离开，再结束进程。
    // 都在循环线程上。
    class Shutdown {
    public:
        // finish 清理并结束进程。
        Shutdown(Loop& loop, Commands& commands, std::function<void()> finish)
        : mLoop(loop),
          mCommands(commands),
          mFinish(std::move(finish)) {}

        void               request();
        [[nodiscard]] bool requested() const { return mAsked.has_value(); }

    private:
        void step();
        void leave();

        Loop&                                  mLoop;
        Commands&                              mCommands;
        std::function<void()>                  mFinish;
        std::optional<Loop::Clock::time_point> mAsked;
        bool                                   mSaving  = false; // 开着自己的存档
        bool                                   mAsking  = false; // 正在问引擎在不在存档里
        bool                                   mLeaving = false; // 已经让引擎离开
    };
} // namespace runtime
