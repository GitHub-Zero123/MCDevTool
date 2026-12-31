#pragma once

#include <atomic>
#include <cstdint>
#include <optional>

#include <time.h>

// 时钟，以及在一个整数上睡眠和唤醒（相当于 Linux 的 futex）。
namespace runtime::bionic {
    // 安卓的时钟编号 → 苹果的。
    std::optional<clockid_t> hostClock(int androidClock);
    // 离 clock 走到 deadline 还有多少纳秒，已经过去时为负。太久远的截短，免得在内核里溢出。
    std::int64_t nanosecondsUntil(clockid_t clock, const timespec& deadline);

    // *word 等于 value 时睡下，直到被唤醒；也可能提前醒来。到了 timeout（纳秒）返回 false。
    bool waitOn(const std::atomic<std::uint32_t>& word, std::uint32_t value, std::optional<std::int64_t> timeout = {});
    void wake(const std::atomic<std::uint32_t>& word, bool all);
} // namespace runtime::bionic
