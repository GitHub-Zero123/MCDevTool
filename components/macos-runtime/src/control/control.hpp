#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <string_view>

#include "commands.hpp"
#include "input_channel.hpp"
#include "jobs.hpp"
#include "screenshots.hpp"
#include "shutdown.hpp"
#include "window_channel.hpp"

namespace runtime {
    // 控制通道：mcdk 等工具经一个 socket 查看和操作游戏，协议见 PROTOCOL.md。启动命令和结束游戏
    // 也在这里，因为它们同样靠让引擎执行 Python。
    class Control {
    public:
        // 打开 socket，开始接受连接；窗口建好之前，与窗口有关的请求会被回绝。
        Control();

        // 主线程，窗口建好之后。
        void attach(Input& input, Window& window);
        // 渲染线程，每画完一帧、还没有交给系统的时候。
        void frame();
        // 引擎的主线程，每帧一次。
        void tick() { mReloads.pass(); }

        // 任何线程。
        void runtimeMessage(std::string_view json);
        void requestExit();

    private:
        // 与窗口有关的两组方法。
        struct Desk {
            Input&        input;
            InputChannel  inputs;
            WindowChannel windows;

            Desk(Loop& loop, Input& source, Window& window)
            : input(source),
              inputs(loop, source, window),
              windows(loop, window) {}
        };

        bool               handle(int client, const std::string& method, const Json& params, const Reply& reply);
        [[nodiscard]] Json status() const;
        void               pass();
        void               wake(bool inputDue);
        void               keepAwake();

        Loop                  mLoop;
        Server                mServer;
        Commands              mCommands;
        Screenshots           mScreenshots;
        JobQueue              mReloads{mLoop, 4}; // 在引擎的主线程上走
        Shutdown              mShutdown;
        std::string           mRuntimeId; // 每次启动都不同
        std::unique_ptr<Desk> mOwnedDesk;
        std::atomic<Desk*>    mDesk{nullptr};
        std::atomic<bool>     mPassPending{false};
        std::atomic<bool>     mInputDue{false};      // 又画完一帧，可以送下一个输入事件了
        std::atomic<bool>     mPassed{false};        // 上次查看之后送过
        bool                  mKeepingAwake = false; // 循环线程
    };
} // namespace runtime
