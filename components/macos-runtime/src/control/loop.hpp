#pragma once

#include <array>
#include <chrono>
#include <functional>
#include <map>
#include <mutex>
#include <thread>

namespace runtime {
    // 控制通道的线程：等 socket、信号、定时和别的线程交来的任务，没有事时睡着。
    // 控制通道各部分的状态都只在这个线程上读写，不用加锁；下面称它“循环线程”。
    class Loop {
    public:
        using Clock = std::chrono::steady_clock;
        using Task  = std::function<void()>;

        // 一个 socket：等哪些事由 events 说，等到之后调用 ready。
        struct Source {
            std::function<short()>     events;
            std::function<void(short)> ready;
        };

        Loop();
        ~Loop();
        Loop(const Loop&)            = delete;
        Loop& operator=(const Loop&) = delete;

        // 任何线程。时间相同的按交来的顺序运行。
        void post(Task task) { postAt({}, std::move(task)); }
        void postAt(Clock::time_point time, Task task);

        // 循环线程。
        void watch(int descriptor, Source source) { mSources[descriptor] = std::move(source); }
        void unwatch(int descriptor) { mSources.erase(descriptor); }
        void onSignal(int signal, Task task);

    private:
        void run();
        void runDue();
        void readWake();
        int  timeout();

        std::mutex                             mMutex; // 只保护 mTasks
        std::multimap<Clock::time_point, Task> mTasks;
        std::map<int, Source>                  mSources;
        std::map<int, Task>                    mSignals;
        std::array<int, 2>                     mWake{-1, -1};
        bool                                   mRunning = true; // 由最后一个任务清掉
        std::thread                            mThread;
    };
} // namespace runtime
