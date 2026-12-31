#pragma once

// 现有的网络代码按 Winsock 书写。POSIX 上在这里补齐同名的类型和函数，两个平台共用一份实现。
// SOCKET 保持指针宽度：现有代码会把它存进 void*。
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#pragma comment(lib, "ws2_32.lib")
#else
#include <arpa/inet.h>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

using SOCKET = std::intptr_t;

inline constexpr SOCKET INVALID_SOCKET = -1;
inline constexpr int    SOCKET_ERROR   = -1;
inline constexpr int    SD_BOTH        = SHUT_RDWR;
inline constexpr int    WSAEWOULDBLOCK = EWOULDBLOCK;
inline constexpr int    WSAETIMEDOUT   = ETIMEDOUT;
inline constexpr int    WSAEADDRINUSE  = EADDRINUSE;

struct WSADATA {};
inline constexpr int MAKEWORD(int low, int high) { return low | (high << 8); }
inline int           WSAStartup(int, WSADATA*) { return 0; }
inline int           WSACleanup() { return 0; }
inline int           WSAGetLastError() { return errno; }

inline int closesocket(SOCKET socket) { return ::close(static_cast<int>(socket)); }

inline int ioctlsocket(SOCKET socket, unsigned long command, unsigned long* argument) {
    int value = static_cast<int>(*argument);
    return ::ioctl(static_cast<int>(socket), command, &value);
}

inline int getsockname(SOCKET socket, sockaddr* address, int* length) {
    auto      size   = static_cast<socklen_t>(*length);
    const int result = ::getsockname(static_cast<int>(socket), address, &size);
    *length          = static_cast<int>(size);
    return result;
}

inline int getpeername(SOCKET socket, sockaddr* address, int* length) {
    auto      size   = static_cast<socklen_t>(*length);
    const int result = ::getpeername(static_cast<int>(socket), address, &size);
    *length          = static_cast<int>(size);
    return result;
}
#endif

namespace MCDevTool::Detail {
    // 收发超时。Winsock 用毫秒整数，POSIX 用 timeval。
    inline void setSocketTimeout(SOCKET socket, int option, int milliseconds) {
#ifdef _WIN32
        const DWORD value = static_cast<DWORD>(milliseconds);
        setsockopt(socket, SOL_SOCKET, option, reinterpret_cast<const char*>(&value), sizeof(value));
#else
        const timeval value{milliseconds / 1000, static_cast<suseconds_t>((milliseconds % 1000) * 1000)};
        setsockopt(static_cast<int>(socket), SOL_SOCKET, option, &value, sizeof(value));
#endif
    }

    inline void setSocketNoDelay(SOCKET socket) {
        const int value = 1;
        setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&value), sizeof(value));
    }
} // namespace MCDevTool::Detail
