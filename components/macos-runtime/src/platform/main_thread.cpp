#include "main_thread.hpp"

#include <memory>

#include <dispatch/dispatch.h>

namespace runtime {
    void onMainThread(std::function<void()> task, std::chrono::milliseconds delay) {
        const auto run = [](void* context) {
            const std::unique_ptr<std::function<void()>> owned{static_cast<std::function<void()>*>(context)};
            (*owned)();
        };
        auto* const context = new std::function<void()>(std::move(task));
        if (delay.count() == 0) {
            ::dispatch_async_f(::dispatch_get_main_queue(), context, run);
        } else {
            const auto time = ::dispatch_time(DISPATCH_TIME_NOW, std::chrono::nanoseconds(delay).count());
            ::dispatch_after_f(time, ::dispatch_get_main_queue(), context, run);
        }
    }
} // namespace runtime
