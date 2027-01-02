#pragma once

#include <deque>
#include <functional>
#include <list>
#include <memory>
#include <string>
#include <vector>

#include "server.hpp"

namespace runtime {
    // 让引擎执行 Python：控制通道的 submit 等方法，和 --command 给出的启动命令。
    // 同一时刻只有一个在执行，先来的先执行；带条件的每 0.1 秒问一次，成立之前不挡着后面的。
    // 都在循环线程上。
    class Commands {
    public:
        // ready 在可以执行 Python 时调用一次。
        Commands(Loop& loop, std::function<void()> ready) : mLoop(loop), mReady(std::move(ready)) {}

        // 控制通道的四个方法，返回请求现在的样子。
        Json submit(const Json& params);
        Json result(const Json& params);
        Json cancel(const Json& params);
        Json release(const Json& params);

        // 启动命令，每一条等前一条完成，有一条不成功就到此为止。其中的 readiness（默认 scripts）和
        // wait_for（一个 Python 表达式，成立之后才执行）是给我们看的，不交给引擎。
        void start(const std::vector<std::string>& commands);

        // 引擎发来的运行状态，从中得知什么时候可以执行 Python、脚本什么时候就绪。message 是 text 解析出来的。
        void runtimeMessage(const std::string& text, const Json& message);

        // 正在退出，放弃还没开始执行的。
        void stop();
        // 插到最前面，求一个表达式的值；引擎拒绝时给出空。
        void evaluate(std::string expression, std::function<void(const Json&)> done);

        [[nodiscard]] bool        pythonReady() const { return mPython; }
        [[nodiscard]] bool        scriptsReady() const { return mScripts; }
        [[nodiscard]] bool        running() const { return mBusy; }
        [[nodiscard]] std::size_t queued() const;

    private:
        enum class State { Queued, Running, Completed, Failed, Cancelled };
        struct Request {
            std::string                         id; // 控制通道的请求才有，结果留着等人来取
            Json                                command;
            Json                                condition; // 没有时为空，成立之后也清空
            bool                                needsScripts = false;
            Json                                asked; // 当初要的是什么，同一个编号再来时用来比较
            State                               state = State::Queued;
            Json                                value; // 失败时是原因
            Loop::Clock::time_point             nextAsk;
            std::function<void(const Request&)> done; // 其余的在结束时调用它，然后就忘掉
        };
        using Entry = std::shared_ptr<Request>;

        void  call(const Json& command, std::function<void(bool succeeded, const Json& value)> answer);
        void  pump();
        void  finish(const Entry& request, State state, Json value);
        void  startNext();
        void  tryPython();
        Entry find(const Json& params) const;

        static Json describe(const Request& request);

        Loop&                 mLoop;
        std::function<void()> mReady;
        std::list<Entry>      mRequests;
        std::deque<Entry>     mStartup;         // 还没轮到的启动命令
        bool                  mBusy    = false; // 引擎正在执行一个
        bool                  mAsked   = false; // 已经开始试探 Python 能不能用
        bool                  mPython  = false;
        bool                  mScripts = false;
    };
} // namespace runtime
