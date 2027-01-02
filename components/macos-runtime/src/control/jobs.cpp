#include "jobs.hpp"

#include <algorithm>

namespace runtime {
    bool JobQueue::add(std::shared_ptr<Job> job) {
        {
            const std::lock_guard lock(mMutex);
            if (mJobs.size() >= mLimit) return false;
            mJobs.push_back(job);
        }
        watch(job);
        return true;
    }

    void JobQueue::pass() {
        std::shared_ptr<Job> job;
        {
            const std::lock_guard lock(mMutex);
            if (mJobs.empty()) return;
            job = mJobs.front();
        }
        auto result = job->step();
        if (result && take(job)) job->reply(std::move(*result));
    }

    std::size_t JobQueue::interrupt(std::string_view code, const std::function<bool(const Job&)>& which) {
        std::vector<std::shared_ptr<Job>> chosen;
        {
            const std::lock_guard lock(mMutex);
            std::erase_if(mJobs, [&](const auto& job) {
                if (!which(*job)) return false;
                chosen.push_back(job);
                return true;
            });
        }
        for (const auto& job : chosen) job->reply(job->interrupted(code));
        return chosen.size();
    }

    std::size_t JobQueue::size() const {
        const std::lock_guard lock(mMutex);
        return mJobs.size();
    }

    // 每走一步时限都会推后，所以到时候再看一眼。
    void JobQueue::watch(const std::shared_ptr<Job>& job) {
        mLoop.postAt(job->deadline, [this, watched = std::weak_ptr(job)] {
            if (const auto job = watched.lock()) expire(job);
        });
    }

    void JobQueue::expire(const std::shared_ptr<Job>& job) {
        if (job->deadline.load() > Loop::Clock::now()) return watch(job);
        // 前面还有别的，就不是主线程不理它，而是没有轮到。
        bool first = false;
        if (take(job, &first)) job->reply(job->interrupted(first ? "window_thread_timeout" : "busy"));
    }

    // 从队列里取走；已经被别的线程答过时返回 false。
    bool JobQueue::take(const std::shared_ptr<Job>& job, bool* first) {
        const std::lock_guard lock(mMutex);
        const auto            found = std::ranges::find(mJobs, job);
        if (found == mJobs.end()) return false;
        if (first != nullptr) *first = found == mJobs.begin();
        mJobs.erase(found);
        return true;
    }
} // namespace runtime
