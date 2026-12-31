#include "capture.hpp"

#include <algorithm>
#include <chrono>
#include <memory>
#include <stdexcept>
#include <thread>

#include "TracyFileWrite.hpp"
#include "TracyMemory.hpp"
#include "TracyProtocol.hpp"
#include "TracySysUtil.hpp"
#include "TracyWorker.hpp"
#include "result_builder.hpp"

using namespace mcdev::tracy_bridge;

namespace {

using Clock = std::chrono::steady_clock;
constexpr std::int64_t MaximumCaptureMemoryBytes = 512ll * 1024 * 1024;

std::string handshakeError(std::uint8_t status) {
    switch (status) {
    case tracy::HandshakeNotAvailable:
        return "The game Tracy endpoint is already connected to another profiler";
    case tracy::HandshakeDropped:
        return "The game disconnected during the Tracy handshake";
    default:
        return {};
    }
}

} // namespace

std::optional<std::string> tracy::capture(
    const CaptureOptions& options, const std::atomic<bool>& stopRequested, std::atomic<Status>& status
) {
    const auto physicalMemory = static_cast<std::int64_t>(tracy::GetPhysicalMemorySize());
    const auto requestedMemoryLimit = static_cast<std::int64_t>(options.memoryLimitPercent)
        * physicalMemory / 100;
    const auto memoryLimit = std::min(requestedMemoryLimit, MaximumCaptureMemoryBytes);
    tracy::Worker worker(options.address.c_str(), options.port, memoryLimit);
    const auto connectStarted = Clock::now();
    while (!worker.HasData()) {
        if (stopRequested.load(std::memory_order_relaxed)) {
            worker.Disconnect();
            throw std::runtime_error("Native profile capture was cancelled before connecting");
        }
        const auto handshake = worker.GetHandshakeStatus();
        if (handshake == tracy::HandshakeProtocolMismatch) {
            worker.Disconnect();
            return std::nullopt;
        }
        if (const auto error = handshakeError(handshake); !error.empty()) {
            worker.Disconnect();
            throw std::runtime_error(error);
        }
        if (Clock::now() - connectStarted >= std::chrono::seconds(15)) {
            worker.Disconnect();
            throw std::runtime_error("Timed out while connecting to the game Tracy endpoint");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }

    status.store(Status::Capturing, std::memory_order_release);
    const auto capturedAt = Clock::now();
    bool finished = false;
    while (!finished && worker.IsConnected()) {
        finished = stopRequested.load(std::memory_order_relaxed)
            || Clock::now() - capturedAt >= std::chrono::seconds(options.maximumSeconds);
        if (finished) worker.Disconnect();
        else std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    const auto completedAt = Clock::now();
    status.store(Status::Finalizing, std::memory_order_release);

    auto file = std::unique_ptr<tracy::FileWrite>(
        tracy::FileWrite::Open(options.tracePath.c_str(), tracy::FileCompression::Zstd, 3, 2)
    );
    if (!file) throw std::runtime_error("Unable to create the temporary Tracy capture file");
    worker.Write(*file, false);
    file->Finish();

    const double capturedSeconds = std::chrono::duration<double>(completedAt - capturedAt).count();
    const bool memoryLimitHit = tracy::memUsage.load(std::memory_order_relaxed) >= memoryLimit;
    const auto failure = worker.GetFailureType();
    const char* stopReason = finished ? ""
        : failure != tracy::Worker::Failure::None ? tracy::Worker::GetFailureString(failure)
        : memoryLimitHit ? "The capture reached its memory limit."
        : "The game closed the connection.";
    return buildResultJson(worker, capturedSeconds, options.maximumZones, memoryLimitHit, stopReason);
}
