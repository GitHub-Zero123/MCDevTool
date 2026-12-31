#include "android.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <map>
#include <mutex>
#include <vector>

#include <android/looper.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <unistd.h>

// 一个线程等待描述符的地方。游戏线程每帧来问一次，主线程的由系统的主队列代为等待。
struct ALooper {
    struct Watch {
        int                  identifier = 0;
        short                events     = 0;
        ALooper_callbackFunc callback   = nullptr;
        void*                data       = nullptr;
        dispatch_source_t    source     = nullptr; // 只有主线程的才有
    };
    struct Ready {
        int   descriptor;
        int   identifier;
        int   events;
        void* data;
    };

    explicit ALooper(bool main) : isMain(main) {
        ::pipe(wakePipe.data());
        for (const int end : wakePipe) {
            ::fcntl(end, F_SETFD, FD_CLOEXEC);
            ::fcntl(end, F_SETFL, O_NONBLOCK);
        }
    }
    ~ALooper() {
        for (const int end : wakePipe) ::close(end);
    }

    void wake() const { (void)::write(wakePipe[1], "", 1); } // 管道满了说明已经叫过

    void add(int descriptor, Watch watch) {
        remove(descriptor);
        if (isMain) {
            watch.source = ::dispatch_source_create(
                DISPATCH_SOURCE_TYPE_READ,
                static_cast<uintptr_t>(descriptor),
                0,
                ::dispatch_get_main_queue()
            );
            ::dispatch_set_context(watch.source, this);
            ::dispatch_source_set_event_handler_f(watch.source, [](void* looper) {
                static_cast<ALooper*>(looper)->wait(0);
            });
            ::dispatch_resume(watch.source);
        }
        {
            const std::lock_guard lock(mutex);
            watches[descriptor] = watch;
        }
        wake(); // 正在等待的线程要重新列一遍
    }

    bool remove(int descriptor) {
        const std::lock_guard lock(mutex);
        const auto            found = watches.find(descriptor);
        if (found == watches.end()) {
            return false;
        }
        if (found->second.source != nullptr) {
            ::dispatch_source_cancel(found->second.source);
            ::dispatch_release(found->second.source);
        }
        watches.erase(found);
        return true;
    }

    // 等一次，运行有动静的回调；没有回调的放进 ready。返回 ALOOPER_POLL_*。
    int wait(int timeout) {
        std::vector<pollfd> descriptors{{wakePipe[0], POLLIN, 0}};
        {
            const std::lock_guard lock(mutex);
            for (const auto& [descriptor, watch] : watches) descriptors.push_back({descriptor, watch.events, 0});
        }
        const int count = ::poll(descriptors.data(), static_cast<nfds_t>(descriptors.size()), timeout);
        if (count <= 0) {
            return count == 0 ? ALOOPER_POLL_TIMEOUT : errno == EINTR ? ALOOPER_POLL_WAKE : ALOOPER_POLL_ERROR;
        }

        std::array<char, 64> drained{};
        while (descriptors[0].revents != 0 && ::read(wakePipe[0], drained.data(), drained.size()) > 0) {}
        int result = ALOOPER_POLL_WAKE;
        for (std::size_t index = 1; index < descriptors.size(); ++index) {
            const auto [descriptor, asked, happened] = descriptors[index];
            Watch watch;
            {
                const std::lock_guard lock(mutex);
                const auto            found = watches.find(descriptor);
                if (happened == 0 || found == watches.end()) continue; // 可能刚被前一个回调去掉
                watch = found->second;
            }
            const int events = ((happened & POLLIN) != 0 ? ALOOPER_EVENT_INPUT : 0)
                             | ((happened & POLLOUT) != 0 ? ALOOPER_EVENT_OUTPUT : 0)
                             | ((happened & POLLERR) != 0 ? ALOOPER_EVENT_ERROR : 0)
                             | ((happened & POLLHUP) != 0 ? ALOOPER_EVENT_HANGUP : 0)
                             | ((happened & POLLNVAL) != 0 ? ALOOPER_EVENT_INVALID : 0);
            if (watch.callback == nullptr) {
                ready.push_back({descriptor, watch.identifier, events, watch.data});
                continue;
            }
            if (watch.callback(descriptor, events, watch.data) == 0) remove(descriptor);
            result = ALOOPER_POLL_CALLBACK;
        }
        return result;
    }

    const bool           isMain;
    std::atomic<int>     references{1};
    std::array<int, 2>   wakePipe{-1, -1};
    std::mutex           mutex;
    std::map<int, Watch> watches;
    std::vector<Ready>   ready; // 只有等待的线程自己用
};

namespace runtime {
    namespace {
        void acquire(ALooper* looper) { ++looper->references; }
        void release(ALooper* looper) {
            if (--looper->references == 0) delete looper;
        }

        struct Current {
            ALooper* looper = nullptr;
            ~Current() {
                if (looper != nullptr) release(looper);
            }
        };
        thread_local Current tCurrent;

        ALooper* prepare(int) {
            if (tCurrent.looper == nullptr) tCurrent.looper = new ALooper(::pthread_main_np() != 0);
            return tCurrent.looper;
        }
        ALooper* forThread() { return tCurrent.looper; }

        int pollOnce(int timeout, int* descriptor, int* events, void** data) {
            ALooper::Ready found{0, 0, 0, nullptr};
            int            result = ALOOPER_POLL_ERROR;
            if (auto* looper = tCurrent.looper; looper != nullptr) {
                if (looper->ready.empty()) result = looper->wait(timeout);
                if (!looper->ready.empty()) {
                    found  = looper->ready.front();
                    result = found.identifier;
                    looper->ready.erase(looper->ready.begin());
                }
            }
            if (descriptor != nullptr) *descriptor = found.descriptor;
            if (events != nullptr) *events = found.events;
            if (data != nullptr) *data = found.data;
            return result;
        }

        int addDescriptor(
            ALooper*             looper,
            int                  descriptor,
            int                  identifier,
            int                  events,
            ALooper_callbackFunc callback,
            void*                data
        ) {
            if (callback == nullptr && identifier < 0) {
                return -1;
            }
            const auto wanted = static_cast<short>(
                ((events & ALOOPER_EVENT_INPUT) != 0 ? POLLIN : 0)
                | ((events & ALOOPER_EVENT_OUTPUT) != 0 ? POLLOUT : 0)
            );
            looper->add(descriptor, {identifier, wanted, callback, data});
            return 1;
        }
        int  removeDescriptor(ALooper* looper, int descriptor) { return looper->remove(descriptor); }
        void wake(ALooper* looper) { looper->wake(); }
    } // namespace

    Symbols looperSymbols() {
        return {
            {"ALooper_prepare", address(prepare)},
            {"ALooper_forThread", address(forThread)},
            {"ALooper_acquire", address(acquire)},
            {"ALooper_release", address(release)},
            {"ALooper_addFd", address(addDescriptor)},
            {"ALooper_removeFd", address(removeDescriptor)},
            {"ALooper_pollOnce", address(pollOnce)},
            {"ALooper_wake", address(wake)},
        };
    }

    void prepareMainLooper() { prepare(0); }

    void runOnMainThread(const std::function<void()>& task) {
        if (::pthread_main_np() != 0) {
            task();
            return;
        }
        ::dispatch_sync_f(::dispatch_get_main_queue(), const_cast<std::function<void()>*>(&task), [](void* context) {
            (*static_cast<const std::function<void()>*>(context))();
        });
    }
} // namespace runtime
