#include "capture_session.hpp"

#include <stdexcept>

#ifdef _WIN32
#include <windows.h>
#endif

#include "capture.hpp"

namespace mcdev::tracy_bridge {
namespace {

std::string tracePathForTracy(const std::string& utf8Path) {
#ifdef _WIN32
    const auto wideLength = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8Path.data(), static_cast<int>(utf8Path.size()), nullptr, 0
    );
    if (wideLength <= 0) throw std::runtime_error("The temporary Tracy path is not valid UTF-8");
    std::wstring widePath(static_cast<std::size_t>(wideLength), L'\0');
    MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, utf8Path.data(), static_cast<int>(utf8Path.size()),
        widePath.data(), wideLength
    );

    const auto toSystemPath = [](const std::wstring& value) -> std::string {
        BOOL usedDefault = FALSE;
        const auto length = WideCharToMultiByte(
            CP_ACP, WC_NO_BEST_FIT_CHARS, value.data(), static_cast<int>(value.size()),
            nullptr, 0, nullptr, &usedDefault
        );
        if (length <= 0 || usedDefault) return {};
        std::string result(static_cast<std::size_t>(length), '\0');
        usedDefault = FALSE;
        WideCharToMultiByte(
            CP_ACP, WC_NO_BEST_FIT_CHARS, value.data(), static_cast<int>(value.size()),
            result.data(), length, nullptr, &usedDefault
        );
        return usedDefault ? std::string{} : result;
    };

    if (auto systemPath = toSystemPath(widePath); !systemPath.empty()) return systemPath;

    FILE* placeholder = nullptr;
    if (_wfopen_s(&placeholder, widePath.c_str(), L"wb") == 0 && placeholder) {
        fclose(placeholder);
        const auto shortLength = GetShortPathNameW(widePath.c_str(), nullptr, 0);
        if (shortLength > 1) {
            std::wstring shortPath(static_cast<std::size_t>(shortLength), L'\0');
            const auto written = GetShortPathNameW(widePath.c_str(), shortPath.data(), shortLength);
            DeleteFileW(widePath.c_str());
            if (written > 0 && written < shortLength) {
                shortPath.resize(written);
                if (auto systemPath = toSystemPath(shortPath); !systemPath.empty()) return systemPath;
            }
        } else {
            DeleteFileW(widePath.c_str());
        }
    }
    throw std::runtime_error("The temporary Tracy path cannot be represented by the Windows system code page");
#else
    return utf8Path;
#endif
}

} // namespace

CaptureSession::CaptureSession(CaptureOptions options) : options_(std::move(options)) {}

CaptureSession::~CaptureSession() {
    requestStop();
    join();
}

void CaptureSession::start() {
    thread_ = std::thread([this] { run(); });
}

void CaptureSession::requestStop() noexcept {
    stopRequested_.store(true, std::memory_order_relaxed);
}

void CaptureSession::join() noexcept {
    if (thread_.joinable()) thread_.join();
}

Status CaptureSession::status() const noexcept {
    return status_.load(std::memory_order_acquire);
}

std::string CaptureSession::result() const {
    std::lock_guard lock(valueMutex_);
    return result_;
}

std::string CaptureSession::error() const {
    std::lock_guard lock(valueMutex_);
    return error_;
}

void CaptureSession::run() noexcept {
    try {
        options_.tracePath = tracePathForTracy(options_.tracePath);
        // The game refuses a server of another protocol during the handshake, then the next one tries.
        for (auto* const capture : {tracy_69::capture, tracy_83::capture}) {
            auto result = capture(options_, stopRequested_, status_);
            if (!result) continue;
            {
                std::lock_guard lock(valueMutex_);
                result_ = std::move(*result);
            }
            status_.store(Status::Completed, std::memory_order_release);
            return;
        }
        fail("The game uses a Tracy version that is not supported (supported: 0.11.1, 0.15)");
    } catch (const std::exception& error) {
        fail(error.what());
    } catch (...) {
        fail("Unknown native Tracy bridge failure");
    }
}

void CaptureSession::fail(std::string message) noexcept {
    try {
        std::lock_guard lock(valueMutex_);
        error_ = std::move(message);
    } catch (...) {
        // Keep the ABI failure-safe even under allocation failure.
    }
    status_.store(Status::Failed, std::memory_order_release);
}

} // namespace mcdev::tracy_bridge
