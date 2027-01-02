#include "waiting.hpp"

#include <algorithm>

#include <sys/time.h>
#include <unistd.h>

#include "abi.hpp"
#include "topics.hpp"
#include "translate.hpp"

// 从系统 11 起就在 libSystem 里，标准库自己的 atomic::wait 也用它们；公开的同类接口 14.4 才有。
extern "C" {
int __ulock_wait2(
    std::uint32_t operation,
    const void*   address,
    std::uint64_t value,
    std::uint64_t nanoseconds,
    std::uint64_t
);
int __ulock_wake(std::uint32_t operation, const void* address, std::uint64_t);
}

namespace runtime::bionic {
    namespace {
        constexpr std::uint32_t CompareAndWait = 1; // UL_COMPARE_AND_WAIT
        constexpr std::uint32_t WakeAll        = 0x100;
        constexpr std::uint32_t ReturnError    = 0x1000000; // ULF_NO_ERRNO：返回 -错误码
        constexpr std::int64_t  Second         = 1'000'000'000;
        constexpr std::int64_t  Longest        = 100'000'000; // 秒，约三年

        int getClock(int clock, timespec* time) {
            const auto host = hostClock(clock);
            return host ? checked(::clock_gettime(*host, time)) : fail(EINVAL);
        }

        int getTimeOfDay(TimeValue* time, void*) {
            timeval now;
            ::gettimeofday(&now, nullptr);
            *time = {now.tv_sec, now.tv_usec};
            return 0;
        }
    } // namespace

    std::optional<clockid_t> hostClock(int clock) {
        switch (clock) {
        case 0: // REALTIME
        case 5: // REALTIME_COARSE
            return CLOCK_REALTIME;
        case 1: // MONOTONIC：睡眠时不走，苹果同名的那个会走
        case 4: // MONOTONIC_RAW
        case 6: // MONOTONIC_COARSE
            return CLOCK_UPTIME_RAW;
        case 2:
            return CLOCK_PROCESS_CPUTIME_ID;
        case 3:
            return CLOCK_THREAD_CPUTIME_ID;
        case 7: // BOOTTIME：睡眠时也走
            return CLOCK_MONOTONIC_RAW;
        default:
            return std::nullopt;
        }
    }

    std::int64_t nanosecondsUntil(clockid_t clock, const timespec& deadline) {
        timespec now;
        ::clock_gettime(clock, &now);
        const auto seconds = std::clamp<std::int64_t>(deadline.tv_sec, 0, now.tv_sec + Longest) - now.tv_sec;
        return seconds * Second + deadline.tv_nsec - now.tv_nsec;
    }

    bool waitOn(const std::atomic<std::uint32_t>& word, std::uint32_t value, std::optional<std::int64_t> timeout) {
        if (timeout && *timeout <= 0) {
            return false;
        }
        // 0 表示一直等下去
        return __ulock_wait2(CompareAndWait | ReturnError, &word, value, timeout.value_or(0), 0) != -ETIMEDOUT;
    }

    void wake(const std::atomic<std::uint32_t>& word, bool all) {
        __ulock_wake(CompareAndWait | ReturnError | (all ? WakeAll : 0), &word, 0);
    }

    Symbols timeSymbols() {
        Symbols table{
            {"clock_gettime", address(getClock)},
            {"gettimeofday", address(getTimeOfDay)},
            {"nanosleep", adapted<::nanosleep>()},
            {"usleep", adapted<::usleep>()},
        };
        // tm 的布局相同；时区由系统管
        direct(table, "asctime clock ctime difftime gmtime gmtime_r localtime localtime_r mktime sleep strftime time");
        return table;
    }
} // namespace runtime::bionic
