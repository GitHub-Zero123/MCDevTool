#pragma once

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

namespace runtime {
    // 总是提前拿好下一块画布。画布交给系统之后，要等屏幕刷新、它显示出来，前一块才还回来；窗口被挡住、
    // 最小化或者屏幕睡着时没有刷新，再去要就会一直等下去，引擎的渲染线程也就停在那里。
    // 所以在另一个线程上等：下一块没有到手之前不交出手里这块，引擎接着在它上面画。
    template <class Drawable>
    class DrawableSupply {
    public:
        // acquire 要一块画布，可以阻塞一阵子，要不到时不动它的参数。
        explicit DrawableSupply(std::function<void(Drawable&)> acquire)
        : mAcquire(std::move(acquire)),
          mThread([this] { run(); }) {}

        ~DrawableSupply() {
            {
                const std::lock_guard lock(mMutex);
                mStopping = true;
            }
            mChanged.notify_all();
            mThread.join();
        }

        // 下一块到手了没有。看得见的窗口等到屏幕刷新就有；等得太久说明没有刷新，之后不再等，直到又拿到。
        bool ready(bool waits) {
            std::unique_lock lock(mMutex);
            start();
            const auto limit = std::chrono::milliseconds(mStalled || !waits ? 0 : 100);
            mStalled         = !mChanged.wait_for(lock, limit, [this] { return mNext != nullptr; });
            return !mStalled;
        }

        // 取走准备好的那一块。还没有时一直等：引擎的第一帧，或者表面刚刚重建。
        Drawable next() {
            std::unique_lock lock(mMutex);
            start();
            mChanged.wait(lock, [this] { return mNext != nullptr; });
            auto drawable = std::exchange(mNext, nullptr);
            mChanged.notify_all();
            return drawable;
        }

    private:
        void start() {
            if (!std::exchange(mStarted, true)) mChanged.notify_all();
        }

        void run() {
            std::unique_lock lock(mMutex);
            while (true) {
                mChanged.wait(lock, [this] { return mStopping || (mStarted && mNext == nullptr); });
                if (mStopping) return;
                lock.unlock();
                Drawable drawable = nullptr;
                mAcquire(drawable);
                if (drawable == nullptr) std::this_thread::sleep_for(std::chrono::milliseconds(10)); // 可能是立刻回绝的
                lock.lock();
                mNext = std::move(drawable);
                mChanged.notify_all();
            }
        }

        std::function<void(Drawable&)> mAcquire;
        std::mutex                     mMutex;
        std::condition_variable        mChanged;
        Drawable                       mNext     = nullptr;
        bool                           mStarted  = false; // 引擎开始画了，在这之前要不到
        bool                           mStalled  = false; // 没有屏幕刷新
        bool                           mStopping = false;
        std::thread                    mThread;
    };
} // namespace runtime
