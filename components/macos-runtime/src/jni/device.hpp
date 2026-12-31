#pragma once

#include <cstdint>
#include <string>
#include <vector>

// 这台 Mac 的真实情况，引擎通过几个 Java 类来问。
namespace runtime::device {
    // 单位都是字节。
    std::int64_t totalMemory();
    std::int64_t availableMemory(); // 不用换出别的程序就能给出来的
    std::int64_t footprint();       // 本进程占用的，和“活动监视器”里的数一致

    std::string processorName(); // “Apple M4”
    int         coreCount();
    int         performanceCoreCount();
    int         clusterCount();

    // 其他设备能用来找到这台 Mac 的地址，或者这些网络的广播地址。
    std::vector<std::string> addresses(bool broadcast);
} // namespace runtime::device
