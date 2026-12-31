#pragma once

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>

#include "server.hpp"

namespace runtime {
    // 要在主线程上分几步做完的事，例如一批输入。主线程可能一忙几秒，所以没有人等它：
    // 主线程每一轮让最前面的一件走一步，到时限还没有结果的由循环线程作答，答过的不会再走。
    struct Job {
        virtual ~Job() = default;
        // 主线程。给出结果就结束。
        virtual std::optional<Json> step() = 0;
        // 任何线程。不是由 step 结束时的回答。
        virtual Json interrupted(std::string_view code) = 0;

        Reply                                reply;
        std::atomic<Loop::Clock::time_point> deadline{};
    };

    class JobQueue {
    public:
        JobQueue(Loop& loop, std::size_t limit) : mLoop(loop), mLimit(limit) {}

        // 已经排满时返回 false。
        bool add(std::shared_ptr<Job> job);
        // 主线程。
        void pass();
        // 结束 which 选中的，返回个数。
        std::size_t               interrupt(std::string_view code, const std::function<bool(const Job&)>& which);
        [[nodiscard]] std::size_t size() const;

    private:
        void watch(const std::shared_ptr<Job>& job);
        void expire(const std::shared_ptr<Job>& job);
        bool take(const std::shared_ptr<Job>& job, bool* first = nullptr);

        Loop&                            mLoop;
        std::size_t                      mLimit;
        mutable std::mutex               mMutex; // 只保护 mJobs
        std::deque<std::shared_ptr<Job>> mJobs;
    };
} // namespace runtime
