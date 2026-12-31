#pragma once

#include <cstdint>
#include <string>

// 报给引擎的机器信息。
namespace runtime::bionic {
    struct MemoryUsage { // 字节
        std::uint64_t total;
        std::uint64_t free;
        std::uint64_t cached;
        std::uint64_t available;
    };
    MemoryUsage memoryUsage();
    // 处理器的指令集扩展，写成 /proc/cpuinfo 里的样子。
    std::string cpuFeatureNames();
} // namespace runtime::bionic
