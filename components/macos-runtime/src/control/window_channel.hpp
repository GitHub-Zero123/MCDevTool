#pragma once

#include "../platform/window.hpp"
#include "jobs.hpp"

namespace runtime {
    // 控制通道的 window：查看和改变窗口，协议见 PROTOCOL.md。
    class WindowChannel {
    public:
        WindowChannel(Loop& loop, Window& window) : mWindow(window), mQueue(loop, 16) {}

        // 循环线程。
        void request(const Json& params, const Reply& reply);
        // 主线程。
        void               pass() { mQueue.pass(); }
        [[nodiscard]] bool busy() const { return mQueue.size() != 0; }

    private:
        struct Change;

        Window&  mWindow;
        JobQueue mQueue;
    };
} // namespace runtime
