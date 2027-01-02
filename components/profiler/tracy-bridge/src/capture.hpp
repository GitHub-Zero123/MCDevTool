#pragma once

#include <atomic>
#include <optional>
#include <string>

#include "capture_session.hpp"

namespace mcdev::tracy_bridge {

// Captures with one version of the Tracy server. Empty when the game speaks another protocol.
using Capture = std::optional<std::string>(
    const CaptureOptions& options, const std::atomic<bool>& stopRequested, std::atomic<Status>& status
);

} // namespace mcdev::tracy_bridge

// capture.cpp is compiled once per protocol, each time with `tracy` defined as one of these names.
namespace tracy_69 { mcdev::tracy_bridge::Capture capture; } // Tracy 0.11.1
namespace tracy_83 { mcdev::tracy_bridge::Capture capture; } // Tracy 0.15
