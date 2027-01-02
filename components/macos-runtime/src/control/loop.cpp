#include "loop.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <system_error>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include "../log.hpp"

namespace runtime {
    namespace {
        int gSignalPipe = -1; // 信号处理函数里只能写管道

        void wake(int descriptor, unsigned char signal) {
            (void)::write(descriptor, &signal, 1); // 写满了说明早已叫过
        }
    } // namespace

    Loop::Loop() {
        if (::pipe(mWake.data()) != 0) {
            throw std::system_error(errno, std::generic_category(), "pipe");
        }
        for (const int end : mWake) {
            ::fcntl(end, F_SETFD, FD_CLOEXEC);
            ::fcntl(end, F_SETFL, O_NONBLOCK);
        }
        mThread = std::thread([this] { run(); });
    }

    Loop::~Loop() {
        post([this] { mRunning = false; });
        mThread.join();
        for (const int end : mWake) ::close(end);
    }

    void Loop::postAt(Clock::time_point time, Task task) {
        {
            const std::lock_guard lock(mMutex);
            mTasks.emplace(time, std::move(task));
        }
        wake(mWake[1], 0);
    }

    void Loop::onSignal(int signal, Task task) {
        mSignals[signal] = std::move(task);
        gSignalPipe      = mWake[1];
        std::signal(signal, [](int number) {
            const int error = errno;
            wake(gSignalPipe, static_cast<unsigned char>(number));
            errno = error;
        });
    }

    void Loop::run() {
        std::vector<pollfd> watched;
        while (mRunning) {
            watched.assign({{mWake[0], POLLIN, 0}});
            for (const auto& [descriptor, source] : mSources) {
                watched.push_back({descriptor, source.events(), 0});
            }
            if (::poll(watched.data(), static_cast<nfds_t>(watched.size()), timeout()) < 0 && errno != EINTR) {
                fatal("Launcher", "poll: " + std::generic_category().message(errno));
            }
            if (watched[0].revents != 0) readWake();
            for (const auto& entry : watched) {
                // 处理前一个时可能已经关掉了后一个。
                if (const auto found = mSources.find(entry.fd); entry.revents != 0 && found != mSources.end()) {
                    const auto ready = found->second.ready;
                    ready(entry.revents);
                }
            }
            runDue();
        }
    }

    void Loop::readWake() {
        std::array<unsigned char, 64> bytes{};
        for (ssize_t count = 0; (count = ::read(mWake[0], bytes.data(), bytes.size())) > 0;) {
            for (ssize_t index = 0; index < count; ++index) {
                if (const auto found = mSignals.find(bytes[index]); found != mSignals.end()) found->second();
            }
        }
    }

    void Loop::runDue() {
        const auto        now = Clock::now();
        std::vector<Task> due;
        {
            const std::lock_guard lock(mMutex);
            const auto            end = mTasks.upper_bound(now);
            for (auto entry = mTasks.begin(); entry != end; ++entry) due.push_back(std::move(entry->second));
            mTasks.erase(mTasks.begin(), end);
        }
        for (const auto& task : due) task();
    }

    // 到下一个定时还有多少毫秒，没有就一直等。
    int Loop::timeout() {
        const std::lock_guard lock(mMutex);
        if (mTasks.empty()) return -1;
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(mTasks.begin()->first - Clock::now()).count();
        return static_cast<int>(std::clamp<long long>(left, 0, 60'000));
    }
} // namespace runtime
