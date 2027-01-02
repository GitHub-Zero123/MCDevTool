#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace tracy { class Worker; }

namespace mcdev::tracy_bridge {

std::string buildResultJson(
    tracy::Worker& worker,
    double capturedSeconds,
    std::uint32_t maximumZones,
    bool captureTruncated,
    std::string_view stopReason = {} // why the capture ended before it was asked to
);

} // namespace mcdev::tracy_bridge
