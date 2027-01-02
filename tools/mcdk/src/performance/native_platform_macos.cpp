#include "native_platform.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <string_view>

#include <CommonCrypto/CommonDigest.h>
#include <arpa/inet.h>
#include <dlfcn.h>
#include <libproc.h>

namespace mcdk::performance::native_platform {
    namespace {

        // 进程打开的全部 TCP 套接字，读不到时返回错误。
        std::expected<std::vector<tcp_sockinfo>, ProfilerError> tcpSockets(std::uint32_t pid) {
            std::vector<proc_fdinfo> files;
            while (true) {
                const auto needed = proc_pidinfo(static_cast<int>(pid), PROC_PIDLISTFDS, 0, nullptr, 0);
                if (needed <= 0) break;
                files.resize(static_cast<std::size_t>(needed) / sizeof(proc_fdinfo));
                const auto capacity = static_cast<int>(files.size() * sizeof(proc_fdinfo));
                const auto used     = proc_pidinfo(static_cast<int>(pid), PROC_PIDLISTFDS, 0, files.data(), capacity);
                if (used <= 0) break;
                if (used == capacity) continue; // 两次调用之间又打开了新文件，列表可能不全
                files.resize(static_cast<std::size_t>(used) / sizeof(proc_fdinfo));

                std::vector<tcp_sockinfo> sockets;
                for (const auto& file : files) {
                    socket_fdinfo info{};
                    if (file.proc_fdtype == PROX_FDTYPE_SOCKET
                        && proc_pidfdinfo(
                               static_cast<int>(pid),
                               file.proc_fd,
                               PROC_PIDFDSOCKETINFO,
                               &info,
                               sizeof(info)
                           ) == sizeof(info)
                        && info.psi.soi_kind == SOCKINFO_TCP) {
                        sockets.push_back(info.psi.soi_proto.pri_tcp);
                    }
                }
                return sockets;
            }
            return std::unexpected(
                nativeError("TRACY_DISCOVERY_FAILED", "Unable to list the sockets of the game process.", true)
            );
        }

        std::uint16_t localPort(const tcp_sockinfo& socket) {
            return ntohs(static_cast<std::uint16_t>(socket.tcpsi_ini.insi_lport));
        }

    } // namespace

    std::expected<void*, ProfilerError> loadLibrary(const std::filesystem::path& path) {
        if (void* library = ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL)) return library;
        const char* reason = ::dlerror();
        return std::unexpected(nativeError(
            "NATIVE_COMPONENT_LOAD_FAILED",
            std::string("macOS could not load the Native profiler library: ") + (reason ? reason : "unknown error"),
            true
        ));
    }

    void* findSymbol(void* library, const char* name) noexcept { return ::dlsym(library, name); }

    void unloadLibrary(void* library) noexcept { ::dlclose(library); }

    std::expected<std::uint64_t, ProfilerError> processIdentity(std::uint32_t pid) {
        proc_bsdinfo info{};
        // 第三个参数为 0 时不返回僵尸进程，刚退出还没被回收的游戏同样算不存在。
        if (proc_pidinfo(static_cast<int>(pid), PROC_PIDTBSDINFO, 0, &info, sizeof(info)) != sizeof(info)) {
            return std::unexpected(
                nativeError("GAME_PROCESS_UNAVAILABLE", "The Minecraft process is not available.", true)
            );
        }
        return info.pbi_start_tvsec * 1000000 + info.pbi_start_tvusec;
    }

    std::expected<std::vector<std::uint16_t>, ProfilerError> listeningPorts(std::uint32_t pid) {
        const auto sockets = tcpSockets(pid);
        if (!sockets) return std::unexpected(sockets.error());
        std::vector<std::uint16_t> ports;
        for (const auto& socket : *sockets) {
            const auto port = localPort(socket);
            if (socket.tcpsi_state == TSI_S_LISTEN && (socket.tcpsi_ini.insi_vflag & INI_IPV4) != 0
                && port >= TracyPortStart && port <= TracyPortEnd) {
                ports.push_back(port);
            }
        }
        std::ranges::sort(ports);
        ports.erase(std::ranges::unique(ports).begin(), ports.end());
        return ports;
    }

    std::expected<bool, ProfilerError> endpointConnected(std::uint32_t pid, std::uint16_t port) {
        const auto sockets = tcpSockets(pid);
        if (!sockets) return std::unexpected(sockets.error());
        return std::ranges::any_of(*sockets, [port](const tcp_sockinfo& socket) {
            return socket.tcpsi_state == TSI_S_ESTABLISHED && localPort(socket) == port;
        });
    }

    std::expected<std::string, ProfilerError> sha256File(const std::filesystem::path& path) {
        std::ifstream input(path, std::ios::binary);
        if (!input) {
            return std::unexpected(nativeError("SHA256_READ_FAILED", "The artifact could not be read for hashing."));
        }
        CC_SHA256_CTX context;
        CC_SHA256_Init(&context);
        std::vector<char> buffer(256 * 1024);
        while (input.read(buffer.data(), static_cast<std::streamsize>(buffer.size())) || input.gcount() > 0) {
            CC_SHA256_Update(&context, buffer.data(), static_cast<CC_LONG>(input.gcount()));
        }
        std::array<unsigned char, CC_SHA256_DIGEST_LENGTH> digest{};
        CC_SHA256_Final(digest.data(), &context);
        std::string text;
        for (const auto byte : digest) {
            constexpr std::string_view digits  = "0123456789abcdef";
            text                              += digits[byte >> 4];
            text                              += digits[byte & 15];
        }
        return text;
    }

} // namespace mcdk::performance::native_platform
