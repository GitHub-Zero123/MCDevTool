#include "native_platform.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <fstream>

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <bcrypt.h>
#include <iphlpapi.h>

namespace mcdk::performance::native_platform {
    namespace {

        std::uint64_t fileTimeValue(const FILETIME& value) {
            return (static_cast<std::uint64_t>(value.dwHighDateTime) << 32) | value.dwLowDateTime;
        }

    } // namespace

    std::expected<void*, ProfilerError> loadLibrary(const std::filesystem::path& path) {
        if (HMODULE module = LoadLibraryExW(
                path.c_str(),
                nullptr,
                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32
            )) {
            return module;
        }
        return std::unexpected(
            nativeError("NATIVE_COMPONENT_LOAD_FAILED", "Windows could not load the Native profiler DLL.", true)
        );
    }

    void* findSymbol(void* library, const char* name) noexcept {
        return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(library), name));
    }

    void unloadLibrary(void* library) noexcept { FreeLibrary(static_cast<HMODULE>(library)); }

    std::expected<std::uint64_t, ProfilerError> processIdentity(std::uint32_t pid) {
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
        if (!process) {
            return std::unexpected(
                nativeError("GAME_PROCESS_UNAVAILABLE", "The Minecraft process is not available.", true)
            );
        }
        FILETIME   created{}, exited{}, kernel{}, user{};
        const bool alive = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
        const bool times = GetProcessTimes(process, &created, &exited, &kernel, &user) != FALSE;
        CloseHandle(process);
        if (!alive || !times) {
            return std::unexpected(nativeError("GAME_PROCESS_UNAVAILABLE", "The Minecraft process has exited.", true));
        }
        return fileTimeValue(created);
    }

    std::expected<std::vector<std::uint16_t>, ProfilerError> listeningPorts(std::uint32_t pid) {
        ULONG      size  = 0;
        const auto first = GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0);
        if (first != ERROR_INSUFFICIENT_BUFFER) {
            return std::unexpected(
                nativeError("TRACY_DISCOVERY_FAILED", "Unable to size the Windows TCP listener table.", true)
            );
        }
        std::vector<std::byte> buffer(size);
        auto*                  table = reinterpret_cast<MIB_TCPTABLE_OWNER_PID*>(buffer.data());
        const auto loaded = GetExtendedTcpTable(table, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0);
        if (loaded != NO_ERROR) {
            return std::unexpected(
                nativeError("TRACY_DISCOVERY_FAILED", "Unable to read the Windows TCP listener table.", true)
            );
        }
        std::vector<std::uint16_t> ports;
        for (DWORD index = 0; index < table->dwNumEntries; ++index) {
            const auto& row  = table->table[index];
            const auto  port = ntohs(static_cast<u_short>(row.dwLocalPort));
            if (row.dwOwningPid == pid && port >= TracyPortStart && port <= TracyPortEnd) {
                ports.push_back(port);
            }
        }
        std::sort(ports.begin(), ports.end());
        ports.erase(std::unique(ports.begin(), ports.end()), ports.end());
        return ports;
    }

    std::expected<bool, ProfilerError> endpointConnected(std::uint32_t pid, std::uint16_t port) {
        ULONG      size  = 0;
        const auto first = GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_ALL, 0);
        if (first != ERROR_INSUFFICIENT_BUFFER) {
            return std::unexpected(
                nativeError("TRACY_DISCOVERY_FAILED", "Unable to size the Windows TCP connection table.", true)
            );
        }
        std::vector<std::byte> buffer(size);
        auto*                  table  = reinterpret_cast<MIB_TCPTABLE_OWNER_PID*>(buffer.data());
        const auto             loaded = GetExtendedTcpTable(table, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_ALL, 0);
        if (loaded != NO_ERROR) {
            return std::unexpected(
                nativeError("TRACY_DISCOVERY_FAILED", "Unable to read the Windows TCP connection table.", true)
            );
        }
        for (DWORD index = 0; index < table->dwNumEntries; ++index) {
            const auto& row = table->table[index];
            if (row.dwOwningPid == pid && row.dwState == MIB_TCP_STATE_ESTAB
                && ntohs(static_cast<u_short>(row.dwLocalPort)) == port) {
                return true;
            }
        }
        return false;
    }

    std::expected<std::string, ProfilerError> sha256File(const std::filesystem::path& path) {
        BCRYPT_ALG_HANDLE     algorithm = nullptr;
        BCRYPT_HASH_HANDLE    hash      = nullptr;
        std::vector<UCHAR>    hashObject;
        std::array<UCHAR, 32> digest{};
        auto                  cleanup = [&] {
            if (hash) BCryptDestroyHash(hash);
            if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
        };
        if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) {
            cleanup();
            return std::unexpected(
                nativeError("NATIVE_COMPONENT_HASH_FAILED", "Unable to initialize SHA-256 verification.")
            );
        }
        DWORD objectBytes = 0;
        DWORD copied      = 0;
        if (BCryptGetProperty(
                algorithm,
                BCRYPT_OBJECT_LENGTH,
                reinterpret_cast<PUCHAR>(&objectBytes),
                sizeof(objectBytes),
                &copied,
                0
            )
            < 0) {
            cleanup();
            return std::unexpected(nativeError("NATIVE_COMPONENT_HASH_FAILED", "Unable to inspect SHA-256 provider."));
        }
        hashObject.resize(objectBytes);
        if (BCryptCreateHash(algorithm, &hash, hashObject.data(), objectBytes, nullptr, 0, 0) < 0) {
            cleanup();
            return std::unexpected(nativeError("NATIVE_COMPONENT_HASH_FAILED", "Unable to create SHA-256 state."));
        }
        std::ifstream               input(path, std::ios::binary);
        std::array<char, 64 * 1024> chunk{};
        while (input) {
            input.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
            const auto count = input.gcount();
            if (count > 0
                && BCryptHashData(hash, reinterpret_cast<PUCHAR>(chunk.data()), static_cast<ULONG>(count), 0) < 0) {
                cleanup();
                return std::unexpected(
                    nativeError("NATIVE_COMPONENT_HASH_FAILED", "Unable to hash the Native component.")
                );
            }
        }
        if (!input.eof() || BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0) < 0) {
            cleanup();
            return std::unexpected(
                nativeError("NATIVE_COMPONENT_HASH_FAILED", "Unable to finish Native component verification.")
            );
        }
        cleanup();
        static constexpr char Hex[] = "0123456789abcdef";
        std::string           result;
        result.reserve(digest.size() * 2);
        for (const auto byte : digest) {
            result.push_back(Hex[byte >> 4]);
            result.push_back(Hex[byte & 0x0f]);
        }
        return result;
    }

} // namespace mcdk::performance::native_platform
