#include <mcdk/performance/native_bridge_loader.hpp>

#include <algorithm>
#include <mutex>
#include <string_view>
#include <type_traits>
#include <vector>

#include "native_platform.hpp"

namespace mcdk::performance {
namespace {

    using native_platform::nativeError;

    constexpr std::size_t MaximumResultBytes = 16 * 1024 * 1024;

} // namespace

class NativeBridgeLoader::Impl {
public:
    using Handle = void*;
    using ApiVersion = std::uint32_t (*)();
    using ProtocolVersion = const char* (*)();
    using Start = Handle (*)(const char*, std::uint16_t, std::uint32_t, std::uint32_t, std::uint32_t, const char*);
    using Status = std::int32_t (*)(Handle);
    using Stop = std::int32_t (*)(Handle);
    using Size = std::size_t (*)(Handle);
    using Copy = std::int32_t (*)(Handle, char*, std::size_t);
    using LastSize = std::size_t (*)();
    using LastCopy = std::int32_t (*)(char*, std::size_t);
    using Release = std::int32_t (*)(Handle);
    using Shutdown = void (*)();

    void* module = nullptr;
    ApiVersion apiVersion = nullptr;
    ProtocolVersion protocolVersion = nullptr;
    Start start = nullptr;
    Status status = nullptr;
    Stop stop = nullptr;
    Size resultSize = nullptr;
    Copy copyResult = nullptr;
    Size errorSize = nullptr;
    Copy copyError = nullptr;
    LastSize lastErrorSize = nullptr;
    LastCopy copyLastError = nullptr;
    Release release = nullptr;
    Shutdown shutdownAll = nullptr;

    explicit Impl(std::filesystem::path executable)
    : executableDirectory(std::move(executable)) {}

    void unload() noexcept {
        if (!module) return;
        native_platform::unloadLibrary(module);
        module = nullptr;
    }

    std::filesystem::path executableDirectory;
    mutable std::mutex mutex;
    bool attempted = false;
    std::string reason = "Native component has not been probed.";
};

NativeBridgeLoader::NativeBridgeLoader(std::filesystem::path executableDirectory)
: impl_(std::make_unique<Impl>(std::move(executableDirectory))) {}

NativeBridgeLoader::~NativeBridgeLoader() { shutdown(); }

std::expected<void, ProfilerError> NativeBridgeLoader::initialize() {
    std::lock_guard lock(impl_->mutex);
    if (impl_->module) return {};
    impl_->attempted = true;
    try {
        if (sizeof(void*) != 8) {
            impl_->reason = "Native profiling requires a 64-bit MCDK process.";
            return std::unexpected(nativeError("NATIVE_PLATFORM_UNSUPPORTED", impl_->reason));
        }
        const auto libraryPath = impl_->executableDirectory / NativeComponentFile;
        if (!std::filesystem::is_regular_file(libraryPath)) {
            impl_->reason = "Native profiler component is missing beside mcdk.";
            return std::unexpected(nativeError("NATIVE_COMPONENT_MISSING", impl_->reason, true));
        }
        const auto library = native_platform::loadLibrary(libraryPath);
        if (!library) {
            impl_->reason = library.error().message;
            return std::unexpected(library.error());
        }
        impl_->module = *library;
        const auto resolve = [this](auto& target, const char* name) {
            target = reinterpret_cast<std::remove_reference_t<decltype(target)>>(
                native_platform::findSymbol(impl_->module, name)
            );
            return target != nullptr;
        };
        const bool complete = resolve(impl_->apiVersion, "mcdev_tracy_api_version")
            && resolve(impl_->protocolVersion, "mcdev_tracy_protocol_version")
            && resolve(impl_->start, "mcdev_tracy_start") && resolve(impl_->status, "mcdev_tracy_get_status")
            && resolve(impl_->stop, "mcdev_tracy_stop") && resolve(impl_->resultSize, "mcdev_tracy_result_size")
            && resolve(impl_->copyResult, "mcdev_tracy_copy_result") && resolve(impl_->errorSize, "mcdev_tracy_error_size")
            && resolve(impl_->copyError, "mcdev_tracy_copy_error")
            && resolve(impl_->lastErrorSize, "mcdev_tracy_last_error_size")
            && resolve(impl_->copyLastError, "mcdev_tracy_copy_last_error")
            && resolve(impl_->release, "mcdev_tracy_release")
            && resolve(impl_->shutdownAll, "mcdev_tracy_shutdown_all");
        const char* protocol = complete ? impl_->protocolVersion() : nullptr;
        if (!complete || impl_->apiVersion() != 1 || !protocol || std::string_view(protocol) != "0.11.1") {
            impl_->unload();
            impl_->reason = "Native profiler component exports or protocol version are incompatible.";
            return std::unexpected(nativeError("NATIVE_COMPONENT_INCOMPATIBLE", impl_->reason));
        }
        impl_->reason =
            "Native profiler component is loaded and API/protocol compatible; endpoint discovery remains deferred.";
        return {};
    } catch (const std::exception& error) {
        impl_->unload();
        impl_->reason = std::string("Native component probe failed: ") + error.what();
        return std::unexpected(nativeError("NATIVE_COMPONENT_INVALID", impl_->reason, true));
    } catch (...) {
        impl_->unload();
        impl_->reason = "Native component probe failed with an unknown error.";
        return std::unexpected(nativeError("NATIVE_COMPONENT_INVALID", impl_->reason, true));
    }
}

bool NativeBridgeLoader::available() const noexcept {
    std::lock_guard lock(impl_->mutex);
    return impl_->module != nullptr;
}

std::string NativeBridgeLoader::availabilityReason() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->reason;
}

std::expected<NativeEndpoint, ProfilerError> NativeBridgeLoader::discover(std::uint32_t expectedPid) const {
    if (!available()) return std::unexpected(nativeError("NATIVE_COMPONENT_UNAVAILABLE", availabilityReason(), true));
    if (expectedPid == 0) {
        return std::unexpected(nativeError("GAME_PROCESS_UNAVAILABLE", "Minecraft has not been started.", true));
    }
    const auto identity = native_platform::processIdentity(expectedPid);
    if (!identity) return std::unexpected(identity.error());
    const auto ports = native_platform::listeningPorts(expectedPid);
    if (!ports) return std::unexpected(ports.error());
    if (ports->empty()) {
        return std::unexpected(nativeError("TRACY_ENDPOINT_NOT_FOUND", "No Tracy listener owned by the current game PID was found in ports 8086..8105.", true));
    }
    if (ports->size() != 1) {
        return std::unexpected(nativeError("TRACY_ENDPOINT_AMBIGUOUS", "Multiple Tracy listeners are owned by the current game PID; refusing to guess a port."));
    }
    const auto connected = native_platform::endpointConnected(expectedPid, ports->front());
    if (!connected) return std::unexpected(connected.error());
    if (*connected) {
        return std::unexpected(nativeError(
            "TRACY_ENDPOINT_BUSY",
            "The current game Tracy endpoint is already connected to another profiler.",
            true
        ));
    }
    return NativeEndpoint{expectedPid, ports->front(), *identity};
}

bool NativeBridgeLoader::validateProcess(const NativeEndpoint& endpoint) const noexcept {
    try {
        const auto identity = native_platform::processIdentity(endpoint.pid);
        return identity && *identity == endpoint.identity;
    } catch (...) { return false; }
}

std::expected<NativeCaptureHandle, ProfilerError> NativeBridgeLoader::start(
    std::uint32_t expectedPid,
    std::chrono::seconds duration,
    const std::filesystem::path& tracePath
) {
    auto endpoint = discover(expectedPid);
    if (!endpoint) return std::unexpected(endpoint.error());
    const auto secondIdentity = native_platform::processIdentity(expectedPid);
    const auto secondPorts = native_platform::listeningPorts(expectedPid);
    const auto connected = native_platform::endpointConnected(expectedPid, endpoint->port);
    if (!secondIdentity || !secondPorts || *secondIdentity != endpoint->identity
        || std::find(secondPorts->begin(), secondPorts->end(), endpoint->port) == secondPorts->end()) {
        return std::unexpected(nativeError("TRACY_ENDPOINT_CHANGED", "The game process or Tracy listener changed during discovery.", true));
    }
    if (!connected) return std::unexpected(connected.error());
    if (*connected) {
        return std::unexpected(nativeError(
            "TRACY_ENDPOINT_BUSY",
            "The current game Tracy endpoint became busy before capture could start.",
            true
        ));
    }
    std::filesystem::create_directories(tracePath.parent_path());
    const auto traceUtf8 = tracePath.generic_u8string();
    auto handle = impl_->start(
        "127.0.0.1", endpoint->port, static_cast<std::uint32_t>(duration.count()), 50, 512,
        reinterpret_cast<const char*>(traceUtf8.c_str())
    );
    if (!handle) {
        std::string message = "Unable to start the Native Tracy capture.";
        const auto size = impl_->lastErrorSize();
        if (size > 1 && size <= 64 * 1024) {
            std::vector<char> value(size);
            if (impl_->copyLastError(value.data(), value.size()) == 0) message.assign(value.data());
        }
        return std::unexpected(nativeError("NATIVE_CAPTURE_START_FAILED", std::move(message), true));
    }
    return NativeCaptureHandle{handle, *endpoint};
}

int NativeBridgeLoader::status(const NativeCaptureHandle& capture) const noexcept {
    return capture.value && impl_->module ? impl_->status(capture.value) : -1;
}

void NativeBridgeLoader::stop(const NativeCaptureHandle& capture) const noexcept {
    if (capture.value && impl_->module) (void)impl_->stop(capture.value);
}

std::expected<std::string, ProfilerError> NativeBridgeLoader::result(const NativeCaptureHandle& capture) const {
    const auto size = capture.value && impl_->module ? impl_->resultSize(capture.value) : 0;
    if (size <= 1 || size > MaximumResultBytes) {
        return std::unexpected(nativeError("NATIVE_RESULT_INVALID", "Native profiler result is empty or exceeds the 16 MiB safety limit."));
    }
    std::vector<char> value(size);
    if (impl_->copyResult(capture.value, value.data(), value.size()) != 0) {
        return std::unexpected(nativeError("NATIVE_RESULT_INVALID", "Native profiler result could not be copied."));
    }
    return std::string(value.data());
}

std::string NativeBridgeLoader::error(const NativeCaptureHandle& capture) const {
    const auto size = capture.value && impl_->module ? impl_->errorSize(capture.value) : 0;
    if (size <= 1 || size > 64 * 1024) return "Native Tracy capture failed.";
    std::vector<char> value(size);
    return impl_->copyError(capture.value, value.data(), value.size()) == 0
         ? std::string(value.data()) : "Native Tracy capture failed.";
}

void NativeBridgeLoader::release(NativeCaptureHandle& capture) noexcept {
    if (capture.value && impl_->module) (void)impl_->release(capture.value);
    capture.value = nullptr;
}

void NativeBridgeLoader::shutdown() noexcept {
    std::lock_guard lock(impl_->mutex);
    if (impl_->module) impl_->shutdownAll();
    impl_->unload();
}

std::expected<std::string, ProfilerError> calculateFileSha256(const std::filesystem::path& path) {
    return native_platform::sha256File(path);
}

} // namespace mcdk::performance
