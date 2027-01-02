#pragma once

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "../platform/input.hpp"
#include "../platform/window.hpp"
#include "jobs.hpp"

namespace runtime {
    class Fields;

    // 控制通道的 input：替客户端操作键盘、鼠标和触摸，协议见 PROTOCOL.md。事件走用户输入的同一条路，
    // 系统不知情：用户的光标不动，窗口在后台、被挡住或者开着几个游戏都一样。
    class InputChannel {
    public:
        InputChannel(Loop& loop, Input& input, Window& window) : mInput(input), mWindow(window), mQueue(loop, 16) {}

        // 循环线程。
        void request(int client, const Json& params, const Reply& reply);
        void disconnected(int client);
        // 主线程，每帧一次，每次最多送出一个事件：指针先到，下一帧再按下，和人操作时一样。
        void pass();

        // 任何线程。没有文本框时替输入法把字送进去，像 text 事件那样先叫出文本框。
        void               type(std::string text);
        [[nodiscard]] bool busy() const { return mQueue.size() != 0 || mHolding; }

    private:
        struct Batch;
        struct Release;
        using Clock = Loop::Clock;

        enum class Device { Key, Button, Touch };
        struct Held {
            std::shared_ptr<Batch> by;
            unsigned long          order = 0;
            Input::Point           at;        // 手指最后的位置
            unsigned long long     frame = 0; // 按下时画到第几帧
        };
        struct Snapshot {
            Host::Metrics      metrics;
            Input::Point       pointer;
            bool               focused = false, minimized = false, locked = false, field = false, touching = false;
            Json               held;
            unsigned long long passes = 0;
            Clock::time_point  at;
        };

        void               send(int client, Fields& fields, const Reply& reply);
        void               releaseAll(const Reply& reply);
        [[nodiscard]] Json state() const;
        [[nodiscard]] Json heldBy(const Batch* batch) const; // 空表示所有的
        [[nodiscard]] int  heldModifiers() const;
        bool               releaseOne();
        void               takeSnapshot();

        Input&   mInput;
        Window&  mWindow;
        JobQueue mQueue;

        // 主线程。
        std::map<std::pair<Device, int>, Held> mHeld; // 通道按着的
        unsigned long                          mPressed = 0;
        Json                                   mReleasing; // release_all 时按着的

        // 循环线程：把按住的东西交给连接保管的批次。
        std::map<int, std::vector<std::weak_ptr<Batch>>> mConnections;

        mutable std::mutex             mMutex; // 只保护 mSnapshot
        Snapshot                       mSnapshot;
        std::atomic<Clock::time_point> mLastRequest{};
        std::atomic<bool>              mReleaseAll{false};
        std::atomic<bool>              mHolding{false};
    };
} // namespace runtime
