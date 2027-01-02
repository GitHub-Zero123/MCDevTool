#pragma once

// Native 采集依赖的系统功能：装载组件、认出游戏进程、找到它的 Tracy 端口。
// 实现在 native_platform_windows.cpp 和 native_platform_macos.cpp，由 CMake 按平台选一份。

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include <mcdk/performance/profiler_types.hpp>

namespace mcdk::performance::native_platform {

    inline constexpr std::uint16_t TracyPortStart = 8086;
    inline constexpr std::uint16_t TracyPortEnd   = 8105;

    inline ProfilerError nativeError(std::string code, std::string message, bool retryable = false) {
        if (code.size() > 128) code.resize(128);
        if (message.size() > 4096) message.resize(4096);
        return {.code = std::move(code), .message = std::move(message), .retryable = retryable};
    }

    [[nodiscard]] std::expected<void*, ProfilerError> loadLibrary(const std::filesystem::path& path);
    [[nodiscard]] void*                               findSymbol(void* library, const char* name) noexcept;
    void                                              unloadLibrary(void* library) noexcept;

    // 进程的启动时间。同一个进程号换了主人时，这个值一定不同。
    [[nodiscard]] std::expected<std::uint64_t, ProfilerError> processIdentity(std::uint32_t pid);

    // 进程在 Tracy 端口范围内监听的 IPv4 端口，升序。
    [[nodiscard]] std::expected<std::vector<std::uint16_t>, ProfilerError> listeningPorts(std::uint32_t pid);

    // 进程的这个本地端口上有没有已建立的连接。
    [[nodiscard]] std::expected<bool, ProfilerError> endpointConnected(std::uint32_t pid, std::uint16_t port);

    [[nodiscard]] std::expected<std::string, ProfilerError> sha256File(const std::filesystem::path& path);

} // namespace mcdk::performance::native_platform
